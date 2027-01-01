#include "nvenc.h"
#include "slots.h"
#include "session/startup.h"

#include <d3d11_4.h>
#include <nvEncodeAPI.h>
#include <winrt/base.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <format>
#include <mutex>
#include <thread>
#include <utility>

namespace flux {
namespace {
using Microsoft::WRL::ComPtr;
const GUID codec = NV_ENC_CODEC_H264_GUID;
const GUID preset = NV_ENC_PRESET_P3_GUID;
constexpr auto tuning = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
constexpr unsigned apiVersion = (NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION;
constexpr unsigned aqStrength = 8;

bool valid_bitrate(unsigned bitrate)
{
    return bitrate && bitrate <= 2'000'000'000;
}

void set_bitrate(NV_ENC_RC_PARAMS& rc, unsigned bitrate, const EncoderConfig& config)
{
    rc.averageBitRate = rc.maxBitRate = bitrate;
    rc.vbvBufferSize = rc.vbvInitialDelay = config.vbvFrames * bitrate / config.fps;
}

struct Slot {
    ComPtr<ID3D11Texture2D> texture;
    NV_ENC_REGISTERED_PTR registered = nullptr;
    NV_ENC_INPUT_PTR mapped = nullptr;
    NV_ENC_OUTPUT_PTR output = nullptr;
    NV_ENC_EVENT_PARAMS event{};
    bool locked = false;
    std::vector<std::int8_t> qp;
    AccessUnit unit{};
};

// A removed device may never signal its bitstream or EOS event. Preserve the
// normal completion deadline and check health only on slow completions.
void require_device(ID3D11Device* device)
{
    if (const auto hr = device->GetDeviceRemovedReason(); FAILED(hr)) {
        startup::failure("nvenc_device_removed", hr, device);
        winrt::throw_hresult(hr);
    }
}

void wait_event(HANDLE event, ID3D11Device* device)
{
    const auto deadline = GetTickCount64() + 10'000;
    for (;;) {
        const auto now = GetTickCount64();
        const DWORD wait = now < deadline ? static_cast<DWORD>(std::min<ULONGLONG>(100, deadline - now)) : 0;
        const auto result = WaitForSingleObject(event, wait);
        if (result == WAIT_OBJECT_0)
            return;
        if (result == WAIT_FAILED)
            winrt::throw_last_error();
        require_device(device);
        if (GetTickCount64() >= deadline)
            throw std::runtime_error("NVENC completion event timed out");
    }
}
} // namespace

struct NvEncoder::State {
    const Device gpu;
    const EncoderConfig config;
    const DXGI_FORMAT dxgi;
    const NV_ENC_BUFFER_FORMAT format;
    HMODULE dll = nullptr;
    NV_ENCODE_API_FUNCTION_LIST api{};
    void* encoder = nullptr;
    NV_ENC_INITIALIZE_PARAMS init{};
    NV_ENC_CONFIG encodeConfig{};
    bool dynamicBitrate = false;
    std::string caps;
    std::array<Slot, EncoderSlots::capacity> slots;
    EncoderSlots ring;
    unsigned submitted = 0;
    NV_ENC_EVENT_PARAMS eos{};

    std::mutex lock;
    std::condition_variable changed;
    std::exception_ptr error;
    std::thread worker;

    State(const Device& device, EncoderConfig cfg)
        : gpu(device), config(cfg), dxgi(cfg.bgra ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_NV12),
          format(cfg.bgra ? NV_ENC_BUFFER_FORMAT_ARGB : NV_ENC_BUFFER_FORMAT_NV12), ring(cfg.async) {}
    ~State() noexcept;
    void check(NVENCSTATUS status, const char* action);
    void open();
    void query_caps(unsigned driver);
    void init_encoder();
    void register_event(NV_ENC_EVENT_PARAMS& event);
    void prepare(Slot& slot);
    NVENCSTATUS encode(std::unique_lock<std::mutex>& guard, NV_ENC_PIC_PARAMS& pic);
    void process();
    void extract(Slot& slot);
    void close_input();
};

void NvEncoder::State::check(NVENCSTATUS status, const char* action)
{
    if (status == NV_ENC_SUCCESS)
        return;
    if (error)
        std::rethrow_exception(error);
    // NVENCSTATUS is not an HRESULT. Preserve its own code and query D3D
    // separately in case the driver failure also invalidated the device.
    startup::mark("nvenc_failed", std::format("{}|{}", action, static_cast<int>(status)));
    if (const auto hr = gpu.device->GetDeviceRemovedReason(); FAILED(hr)) {
        startup::failure("nvenc_device_removed", hr, gpu.device.Get());
        error = std::make_exception_ptr(winrt::hresult_error(hr));
        std::rethrow_exception(error);
    }
    const char* detail = encoder && api.nvEncGetLastErrorString ? api.nvEncGetLastErrorString(encoder) : nullptr;
    // A failed map or submission can leave a copied slot without an event.
    // Surface that error on every later call instead of waiting for the slot.
    error = std::make_exception_ptr(std::runtime_error(std::format(
        "{} failed (NVENC {}) {}", action, static_cast<int>(status), detail ? detail : "")));
    std::rethrow_exception(error);
}

void NvEncoder::State::open()
{
    if (!gpu.device || !gpu.context || !config.width || !config.height || (config.width | config.height) % 2 ||
        !config.fps || config.fps > 1000 || !valid_bitrate(config.bitrate) ||
        (config.vbvFrames != 1 && config.vbvFrames != 2))
        throw std::invalid_argument("Invalid D3D11 encoder configuration");
    if (config.spatialAq && config.qpMap)
        throw std::invalid_argument("Spatial AQ and custom QP maps are separate encoder modes");
    dll = LoadLibraryExW(L"nvEncodeAPI64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll)
        winrt::throw_last_error();
    const auto version = std::bit_cast<decltype(&NvEncodeAPIGetMaxSupportedVersion)>(
        GetProcAddress(dll, "NvEncodeAPIGetMaxSupportedVersion"));
    const auto create = std::bit_cast<decltype(&NvEncodeAPICreateInstance)>(
        GetProcAddress(dll, "NvEncodeAPICreateInstance"));
    if (!version || !create)
        throw std::runtime_error("Missing NVENC driver entry points");
    unsigned driver = 0;
    check(version(&driver), "GetMaxSupportedVersion");
    if (driver < apiVersion)
        throw std::runtime_error(std::format("NVENC API {}.{} required, driver supports {}.{}",
            apiVersion >> 4, apiVersion & 15, driver >> 4, driver & 15));
    api.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    check(create(&api), "CreateInstance");

    // LockBitstream can use the same device as the caller's immediate context.
    ComPtr<ID3D11Multithread> guard;
    winrt::check_hresult(gpu.context.As(&guard));
    guard->SetMultithreadProtected(TRUE);
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS session{};
    session.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    session.apiVersion = NVENCAPI_VERSION;
    session.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    session.device = gpu.device.Get();
    check(api.nvEncOpenEncodeSessionEx(&session, &encoder), "OpenEncodeSessionEx");
    query_caps(driver);
    init_encoder();
    for (unsigned i = 0; i < ring.count; ++i)
        prepare(slots[i]);
    if (config.async)
        register_event(eos);
    worker = std::thread([this] { process(); });
}

void NvEncoder::State::query_caps(unsigned driver)
{
    const auto supports = [&](auto countFn, auto listFn, auto value, unsigned& count, auto... args) {
        check(countFn(encoder, args..., &count), "Count encoder options");
        std::vector<decltype(value)> list(count);
        if (count)
            check(listFn(encoder, args..., list.data(), count, &count), "Enumerate encoder options");
        return std::find(list.begin(), list.begin() + count, value) != list.begin() + count;
    };
    unsigned codecs{}, profiles{}, presets{}, formats{};
    if (!supports(api.nvEncGetEncodeGUIDCount, api.nvEncGetEncodeGUIDs, codec, codecs) ||
        !supports(api.nvEncGetEncodeProfileGUIDCount, api.nvEncGetEncodeProfileGUIDs,
                  NV_ENC_H264_PROFILE_HIGH_GUID, profiles, codec) ||
        !supports(api.nvEncGetEncodePresetCount, api.nvEncGetEncodePresetGUIDs, preset, presets, codec))
        throw std::runtime_error("Adapter lacks H.264 High profile or P3 preset");
    check(api.nvEncGetInputFormatCount(encoder, codec, &formats), "GetInputFormatCount");
    std::vector<NV_ENC_BUFFER_FORMAT> inputs(formats);
    check(api.nvEncGetInputFormats(encoder, codec, inputs.data(), formats, &formats), "GetInputFormats");
    const auto has = [&](auto fmt) { return std::find(inputs.begin(), inputs.end(), fmt) != inputs.end(); };
    const auto cap = [&](NV_ENC_CAPS key) {
        NV_ENC_CAPS_PARAM param{};
        param.version = NV_ENC_CAPS_PARAM_VER;
        param.capsToQuery = key;
        int result{};
        check(api.nvEncGetEncodeCaps(encoder, codec, &param, &result), "GetEncodeCaps");
        return result;
    };
    const bool async = cap(NV_ENC_CAPS_ASYNC_ENCODE_SUPPORT) != 0;
    dynamicBitrate = api.nvEncReconfigureEncoder && cap(NV_ENC_CAPS_SUPPORT_DYN_BITRATE_CHANGE);
    if (config.level && (std::cmp_less(config.level, cap(NV_ENC_CAPS_LEVEL_MIN)) ||
                         std::cmp_greater(config.level, cap(NV_ENC_CAPS_LEVEL_MAX))))
        throw std::runtime_error("Unsupported NVENC H.264 level");
    const auto maxWidth = cap(NV_ENC_CAPS_WIDTH_MAX), maxHeight = cap(NV_ENC_CAPS_HEIGHT_MAX);
    if (!has(format) || (config.async && !async) || !cap(NV_ENC_CAPS_SUPPORT_CUSTOM_VBV_BUF_SIZE) ||
        std::cmp_greater(config.width, maxWidth) || std::cmp_greater(config.height, maxHeight))
        throw std::runtime_error("Unsupported NVENC input format, dimensions, VBV or async mode");
    caps = std::format(
        "{{\"sdk_api\":\"{}.{}\",\"driver_api\":\"{}.{}\",\"codec_count\":{},\"profile_count\":{},"
        "\"preset_count\":{},\"input_format_count\":{},\"h264\":true,\"high\":true,\"p3\":true,"
        "\"nv12\":{},\"argb\":{},\"async_supported\":{},\"max_width\":{},\"max_height\":{},"
        "\"async\":{},\"slots\":{},\"input_format\":\"{}\",\"qp_map\":{},\"bitrate\":{},"
        "\"spatial_aq\":{},\"aq_strength\":{},"
        "\"fps\":{},\"vbv_bits\":{},\"gop\":{},\"dynamic_bitrate\":{},\"requested_level\":{}}}",
        apiVersion >> 4, apiVersion & 15, driver >> 4, driver & 15, codecs, profiles, presets, formats,
        has(NV_ENC_BUFFER_FORMAT_NV12), has(NV_ENC_BUFFER_FORMAT_ARGB), async, maxWidth, maxHeight,
        config.async, ring.count, config.bgra ? "ARGB" : "NV12", config.qpMap, config.bitrate,
        config.spatialAq, config.spatialAq ? aqStrength : 0,
        config.fps, config.vbvFrames * config.bitrate / config.fps, 2 * config.fps, dynamicBitrate, config.level);
}

void NvEncoder::State::init_encoder()
{
    NV_ENC_PRESET_CONFIG defaults{};
    defaults.version = NV_ENC_PRESET_CONFIG_VER;
    defaults.presetCfg.version = NV_ENC_CONFIG_VER;
    check(api.nvEncGetEncodePresetConfigEx(encoder, codec, preset, tuning, &defaults), "GetEncodePresetConfigEx");
    encodeConfig = defaults.presetCfg;
    auto& params = encodeConfig;
    params.profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;
    params.gopLength = 2 * config.fps;
    params.frameIntervalP = 1;
    params.frameFieldMode = NV_ENC_PARAMS_FRAME_FIELD_MODE_FRAME;
    auto& rc = params.rcParams;
    rc.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    set_bitrate(rc, config.bitrate, config);
    rc.enableAQ = config.spatialAq;
    rc.aqStrength = config.spatialAq ? aqStrength : 0;
    rc.enableTemporalAQ = rc.enableLookahead = 0;
    rc.lookaheadDepth = 0;
    rc.zeroReorderDelay = 1;
    rc.multiPass = NV_ENC_MULTI_PASS_DISABLED;
    rc.qpMapMode = config.qpMap ? NV_ENC_QP_MAP_DELTA : NV_ENC_QP_MAP_DISABLED;
    auto& h264 = params.encodeCodecConfig.h264Config;
    h264.level = config.level;
    h264.chromaFormatIDC = 1;
    h264.inputBitDepth = h264.outputBitDepth = NV_ENC_BIT_DEPTH_8;
    h264.idrPeriod = params.gopLength;
    h264.repeatSPSPPS = h264.outputAUD = 1;
    h264.enableFillerDataInsertion = 0;
    auto& vui = h264.h264VUIParameters;
    vui.videoSignalTypePresentFlag = vui.colourDescriptionPresentFlag = 1;
    vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
    vui.videoFullRangeFlag = 0;
    vui.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
    vui.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
    vui.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;

    init.version = NV_ENC_INITIALIZE_PARAMS_VER;
    init.encodeGUID = codec;
    init.presetGUID = preset;
    init.tuningInfo = tuning;
    init.encodeWidth = init.darWidth = config.width;
    init.encodeHeight = init.darHeight = config.height;
    init.frameRateNum = config.fps;
    init.frameRateDen = 1;
    init.enablePTD = 1;
    init.enableEncodeAsync = config.async;
    init.encodeConfig = &params;
    const auto result = api.nvEncInitializeEncoder(encoder, &init);
    if (config.qpMap && (result == NV_ENC_ERR_UNSUPPORTED_PARAM || result == NV_ENC_ERR_INVALID_PARAM)) {
        require_device(gpu.device.Get());
        startup::mark("nvenc_failed", std::format("InitializeEncoder|{}", static_cast<int>(result)));
        throw QpMapRejected();
    }
    check(result, "InitializeEncoder");
}

void NvEncoder::State::register_event(NV_ENC_EVENT_PARAMS& event)
{
    winrt::handle handle(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!handle)
        winrt::throw_last_error();
    NV_ENC_EVENT_PARAMS params{};
    params.version = NV_ENC_EVENT_PARAMS_VER;
    params.completionEvent = handle.get();
    check(api.nvEncRegisterAsyncEvent(encoder, &params), "RegisterAsyncEvent");
    event = params;
    handle.detach();
}

void NvEncoder::State::prepare(Slot& slot)
{
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = config.width;
    desc.Height = config.height;
    desc.Format = dxgi;
    desc.SampleDesc.Count = desc.MipLevels = desc.ArraySize = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    winrt::check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, &slot.texture));
    NV_ENC_REGISTER_RESOURCE resource{};
    resource.version = NV_ENC_REGISTER_RESOURCE_VER;
    resource.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    resource.width = config.width;
    resource.height = config.height;
    resource.resourceToRegister = slot.texture.Get();
    resource.bufferFormat = format;
    resource.bufferUsage = NV_ENC_INPUT_IMAGE;
    check(api.nvEncRegisterResource(encoder, &resource), "RegisterResource");
    slot.registered = resource.registeredResource;
    NV_ENC_CREATE_BITSTREAM_BUFFER out{};
    out.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    check(api.nvEncCreateBitstreamBuffer(encoder, &out), "CreateBitstreamBuffer");
    slot.output = out.bitstreamBuffer;
    if (config.async)
        register_event(slot.event);
    if (config.qpMap)
        slot.qp.resize(((config.width + 15) / 16) * ((config.height + 15) / 16));
}

NvEncoder::NvEncoder(const Device& gpu, EncoderConfig config)
    : state_(std::make_unique<State>(gpu, config))
{
    try {
        state_->open();
        startup::device("nvenc_device", gpu.device.Get());
    } catch (const winrt::hresult_error& error) {
        startup::failure("nvenc_initialization", error.code(), gpu.device.Get());
        throw;
    }
}

NvEncoder::~NvEncoder() = default;
std::string NvEncoder::capabilities_json() const { return state_->caps; }

bool NvEncoder::can_submit() const
{
    auto& s = *state_;
    std::lock_guard guard(s.lock);
    if (s.error)
        std::rethrow_exception(s.error);
    return s.ring.available().has_value();
}

void NvEncoder::reconfigure(unsigned bitrate)
{
    auto& s = *state_;
    std::lock_guard guard(s.lock);
    if (s.error)
        std::rethrow_exception(s.error);
    if (s.ring.closed() || !s.ring.empty())
        throw std::logic_error("NVENC rate change requires an open encoder with no pending pictures");
    if (!valid_bitrate(bitrate))
        throw std::invalid_argument("Invalid NVENC bitrate");
    if (bitrate == s.encodeConfig.rcParams.averageBitRate)
        return;
    if (!s.dynamicBitrate)
        throw std::runtime_error("NVENC dynamic bitrate change unsupported");

    auto next = s.encodeConfig;
    set_bitrate(next.rcParams, bitrate, s.config);
    NV_ENC_RECONFIGURE_PARAMS change{};
    change.version = NV_ENC_RECONFIGURE_PARAMS_VER;
    change.reInitEncodeParams = s.init;
    change.reInitEncodeParams.encodeConfig = &next;
    s.check(s.api.nvEncReconfigureEncoder(s.encoder, &change), "ReconfigureEncoder");
    s.encodeConfig = next;
}

NVENCSTATUS NvEncoder::State::encode(std::unique_lock<std::mutex>& guard, NV_ENC_PIC_PARAMS& pic)
{
    return retry_busy(NV_ENC_ERR_ENCODER_BUSY, [&] { return api.nvEncEncodePicture(encoder, &pic); }, [&] {
        // Release the session lock so the output worker can retire earlier frames.
        guard.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        guard.lock();
        if (error && !(pic.encodePicFlags & NV_ENC_PIC_FLAG_EOS))
            std::rethrow_exception(error);
    });
}

void NvEncoder::submit(ID3D11Texture2D* input, std::uint64_t frame, bool forceIdr,
                       std::span<const std::int8_t> qp)
{
    auto& s = *state_;
    std::unique_lock guard(s.lock);
    if (s.error)
        std::rethrow_exception(s.error);
    const auto index = s.ring.available();
    if (!index)
        throw std::logic_error("NVENC is closed or all inputs are in use");
    auto& slot = s.slots[*index];
    if (!input || qp.size() != slot.qp.size())
        throw std::invalid_argument("Missing input or incorrect H.264 QP map size");
    D3D11_TEXTURE2D_DESC desc{};
    input->GetDesc(&desc);
    ComPtr<ID3D11Device> owner;
    input->GetDevice(&owner);
    if (owner.Get() != s.gpu.device.Get() || desc.Format != s.dxgi || desc.Width != s.config.width ||
        desc.Height != s.config.height || desc.ArraySize != 1 || desc.MipLevels != 1 || desc.SampleDesc.Count != 1)
        throw std::invalid_argument("NVENC input texture does not match the session");

    auto& unit = slot.unit;
    unit.frame = frame;
    unit.slot = *index;
    unit.copy_us = now_us();
    s.gpu.context->CopyResource(slot.texture.Get(), input);
    s.ring.copied(*index);
    NV_ENC_MAP_INPUT_RESOURCE map{};
    map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map.registeredResource = slot.registered;
    s.check(s.api.nvEncMapInputResource(s.encoder, &map), "MapInputResource");
    slot.mapped = map.mappedResource;
    NV_ENC_PIC_PARAMS pic{};
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth = pic.inputPitch = s.config.width;
    pic.inputHeight = s.config.height;
    pic.frameIdx = s.submitted;
    pic.inputTimeStamp = frame;
    pic.inputDuration = 1;
    pic.inputBuffer = slot.mapped;
    pic.bufferFmt = map.mappedBufferFmt;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.outputBitstream = slot.output;
    pic.completionEvent = slot.event.completionEvent;
    if (forceIdr || s.submitted == 0)
        pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    if (s.config.qpMap) {
        std::copy(qp.begin(), qp.end(), slot.qp.begin());
        pic.qpDeltaMap = slot.qp.data();
        pic.qpDeltaMapSize = static_cast<unsigned>(slot.qp.size());
    }
    unit.submit_us = now_us();
    const auto result = s.encode(guard, pic);
    // A delayed async frame still owns its event and mapped input. Serial mode
    // permits one outstanding picture and cannot satisfy a request for another.
    if (result != NV_ENC_ERR_NEED_MORE_INPUT || !s.config.async)
        s.check(result, "EncodePicture");
    ++s.submitted;
    s.ring.submitted(*index);
    s.changed.notify_all();
}

void NvEncoder::State::extract(Slot& slot)
{
    NV_ENC_LOCK_BITSTREAM data{};
    data.version = NV_ENC_LOCK_BITSTREAM_VER;
    data.doNotWait = config.async;
    data.outputBitstream = slot.output;
    check(api.nvEncLockBitstream(encoder, &data), "LockBitstream");
    slot.locked = true;
    auto& unit = slot.unit;
    unit.ready_us = now_us();
    // hwEncodeStatus is not the NVENCSTATUS return code. The driver reports
    // nonzero values for successfully locked, decodable pictures.
    if (!data.bitstreamBufferPtr || !data.bitstreamSizeInBytes ||
        data.outputTimeStamp != unit.frame || data.pictureType == NV_ENC_PIC_TYPE_B)
        throw std::runtime_error(std::format(
            "Invalid H.264 access unit: frame {}, timestamp {}, type {}, bytes {}, hw status {}",
            unit.frame, data.outputTimeStamp, static_cast<int>(data.pictureType), data.bitstreamSizeInBytes,
            data.hwEncodeStatus));
    const auto bytes = static_cast<const std::uint8_t*>(data.bitstreamBufferPtr);
    unit.bytes.assign(bytes, bytes + data.bitstreamSizeInBytes);
    unit.idr = data.pictureType == NV_ENC_PIC_TYPE_IDR;
    unit.average_qp = data.frameAvgQP;
    check(api.nvEncUnlockBitstream(encoder, slot.output), "UnlockBitstream");
    slot.locked = false;
    check(api.nvEncUnmapInputResource(encoder, slot.mapped), "UnmapInputResource");
    slot.mapped = nullptr;
    unit.output_us = now_us();
}

void NvEncoder::State::process()
{
    std::unique_lock guard(lock);
    try {
        for (;;) {
            changed.wait(guard, [&] { return ring.closed() || ring.pending(); });
            const auto index = ring.pending();
            if (!index)
                break;
            auto& slot = slots[*index];
            // Never block the producer on an async event. All calls into the
            // session itself stay serialized, including map and bitstream lock.
            if (config.async) {
                guard.unlock();
                wait_event(slot.event.completionEvent, gpu.device.Get());
                guard.lock();
            }
            extract(slot);
            ring.completed(*index);
            changed.notify_all();
        }
    } catch (...) {
        if (!guard.owns_lock())
            guard.lock();
        if (!error)
            error = std::current_exception();
    }
    changed.notify_all();
}

std::optional<AccessUnit> NvEncoder::receive(bool wait)
{
    auto& s = *state_;
    std::unique_lock guard(s.lock);
    if (wait) {
        s.changed.wait(guard, [&] { return s.error || s.ring.ready() || s.ring.empty(); });
    }
    if (s.error)
        std::rethrow_exception(s.error);
    const auto index = s.ring.ready();
    if (!index)
        return std::nullopt;
    auto result = std::move(s.slots[*index].unit);
    s.ring.release(*index);
    return result;
}

void NvEncoder::State::close_input()
{
    std::unique_lock guard(lock);
    if (ring.close()) {
        changed.notify_all();
        // The worker has been signalled and will unwind even if EOS cannot be sent.
        require_device(gpu.device.Get());
        NV_ENC_PIC_PARAMS pic{};
        pic.version = NV_ENC_PIC_PARAMS_VER;
        pic.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
        pic.completionEvent = eos.completionEvent;
        check(encode(guard, pic), "EncodePicture EOS");
        // The worker may have exited on an earlier failure. The owner must
        // observe every accepted async EOS before unregistering resources.
        if (config.async) {
            guard.unlock();
            try {
                wait_event(eos.completionEvent, gpu.device.Get());
            } catch (...) {
                guard.lock();
                if (!error)
                    error = std::current_exception();
            }
            if (!guard.owns_lock())
                guard.lock();
        }
    }
    if (error)
        std::rethrow_exception(error);
}

void NvEncoder::finish()
{
    state_->close_input();
}

NvEncoder::State::~State() noexcept
{
    if (worker.joinable()) {
        try {
            close_input();
        } catch (...) {
            OutputDebugStringW(L"FluxStream: NVENC flush failed.\n");
        }
        worker.join();
    }
    if (encoder) {
        const auto release_event = [&](NV_ENC_EVENT_PARAMS& event) {
            if (event.completionEvent) {
                api.nvEncUnregisterAsyncEvent(encoder, &event);
                CloseHandle(event.completionEvent);
            }
        };
        release_event(eos);
        for (auto& slot : slots) {
            if (slot.locked)
                api.nvEncUnlockBitstream(encoder, slot.output);
            if (slot.mapped)
                api.nvEncUnmapInputResource(encoder, slot.mapped);
            release_event(slot.event);
            if (slot.output)
                api.nvEncDestroyBitstreamBuffer(encoder, slot.output);
            if (slot.registered)
                api.nvEncUnregisterResource(encoder, slot.registered);
        }
        api.nvEncDestroyEncoder(encoder);
    }
    if (dll)
        FreeLibrary(dll);
}

} // namespace flux
