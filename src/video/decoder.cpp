#include "decoder.h"
#include "annex_b.h"
#include "session/startup.h"

#include <d3d11_1.h>
#include <winrt/base.h>
#include <array>
#include <cstring>
#include <format>
#include <limits>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
}

namespace flux {
using Microsoft::WRL::ComPtr;
using winrt::check_hresult;

namespace {
void check_av(int status, const char* operation)
{
    if (status < 0) {
        char message[AV_ERROR_MAX_STRING_SIZE]{};
        av_strerror(status, message, sizeof(message));
        throw std::runtime_error(std::format("{}: {} ({})", operation, message, status));
    }
}

AVPixelFormat select_d3d11(AVCodecContext*, const AVPixelFormat* offered)
{
    for (; *offered != AV_PIX_FMT_NONE; ++offered)
        if (*offered == AV_PIX_FMT_D3D11)
            return *offered;
    return AV_PIX_FMT_NONE; // Never fall back to software decoding.
}
} // namespace

unsigned decoder_slice(const D3D11_TEXTURE2D_DESC& desc, std::uintptr_t index,
                       unsigned width, unsigned height)
{
    if (index >= desc.ArraySize || desc.Format != DXGI_FORMAT_NV12 ||
        desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || !(desc.BindFlags & D3D11_BIND_DECODER) ||
        desc.Width < width || desc.Height < height)
        throw std::runtime_error("Unexpected NV12 decoder texture or invalid array slice");
    return static_cast<unsigned>(index);
}

struct HardwareDecoder::State {
    const DWORD thread = GetCurrentThreadId();
    unsigned width = 0, height = 0, slice = 0, count = 0;
    Micros decoded = 0;
    AVCodecContext* codec = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    ComPtr<ID3D11VideoDevice> video;
    ComPtr<ID3D11VideoContext1> context;
    ComPtr<ID3D11VideoProcessorEnumerator> formats;
    ComPtr<ID3D11VideoProcessor> processor;
    struct Destination {
        ComPtr<ID3D11Texture2D> output;
        ComPtr<ID3D11VideoProcessorOutputView> target;
    };
    std::array<Destination, output_slots> destinations;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11Texture2D> pool;
    std::vector<ComPtr<ID3D11VideoProcessorInputView>> inputs;

    ~State()
    {
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&codec);
    }

    void open(const Device& gpu)
    {
        const auto h264 = avcodec_find_decoder(AV_CODEC_ID_H264);
        if (!h264)
            throw std::runtime_error("FFmpeg H.264 decoder unavailable");
        codec = avcodec_alloc_context3(h264);
        packet = av_packet_alloc();
        frame = av_frame_alloc();
        if (!codec || !packet || !frame)
            throw std::bad_alloc();
        codec->hw_device_ctx = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
        if (!codec->hw_device_ctx)
            throw std::runtime_error("FFmpeg D3D11VA unavailable");
        auto hardware = reinterpret_cast<AVHWDeviceContext*>(codec->hw_device_ctx->data);
        auto d3d = static_cast<AVD3D11VADeviceContext*>(hardware->hwctx);
        // FFmpeg owns these references and releases them with its device context.
        check_hresult(gpu.device.CopyTo(&d3d->device));
        check_hresult(gpu.context.CopyTo(&d3d->device_context));
        check_av(av_hwdevice_ctx_init(codec->hw_device_ctx), "D3D11VA initialization");
        codec->get_format = select_d3d11;
        codec->thread_count = 1;
        codec->thread_type = 0;
        codec->flags |= AV_CODEC_FLAG_LOW_DELAY;
        codec->err_recognition = AV_EF_EXPLODE;
        codec->pkt_timebase = {1, 1'000'000};
        codec->max_pixels = ((width + 15) & ~15u) * ((height + 15) & ~15u);
        check_av(avcodec_open2(codec, h264, nullptr), "avcodec_open2");
    }

    void create_processor(const Device& gpu, unsigned fps)
    {
        device = gpu.device;
        check_hresult(gpu.device.As(&video));
        check_hresult(gpu.context.As(&context));
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputFrameRate = content.OutputFrameRate = {fps, 1};
        content.InputWidth = content.OutputWidth = width;
        content.InputHeight = content.OutputHeight = height;
        content.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
        check_hresult(video->CreateVideoProcessorEnumerator(&content, &formats));
        ComPtr<ID3D11VideoProcessorEnumerator1> conversions;
        check_hresult(formats.As(&conversions));
        constexpr auto inputSpace = DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
        constexpr auto outputSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        BOOL supported = FALSE;
        check_hresult(conversions->CheckVideoProcessorFormatConversion(
            DXGI_FORMAT_NV12, inputSpace, DXGI_FORMAT_B8G8R8A8_UNORM, outputSpace, &supported));
        if (!supported)
            throw std::runtime_error("Video processor lacks BT.709 limited NV12 to full BGRA conversion");
        check_hresult(video->CreateVideoProcessor(formats.Get(), 0, &processor));
        context->VideoProcessorSetStreamAutoProcessingMode(processor.Get(), 0, FALSE);
        context->VideoProcessorSetStreamFrameFormat(processor.Get(), 0, content.InputFrameFormat);
        context->VideoProcessorSetStreamColorSpace1(processor.Get(), 0, inputSpace);
        context->VideoProcessorSetOutputColorSpace1(processor.Get(), outputSpace);
        // A 1080p picture may occupy an array of 1088-line surfaces.
        const RECT visible{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        context->VideoProcessorSetStreamSourceRect(processor.Get(), 0, TRUE, &visible);
        context->VideoProcessorSetStreamDestRect(processor.Get(), 0, TRUE, &visible);

        create_destination(destinations[0]);
    }

    void create_destination(Destination& dst)
    {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        check_hresult(device->CreateTexture2D(&desc, nullptr, &dst.output));
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{};
        view.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        check_hresult(video->CreateVideoProcessorOutputView(dst.output.Get(), formats.Get(), &view, &dst.target));
    }

    void convert(Destination& dst)
    {
        if (!dst.target)
            create_destination(dst);
        auto texture = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        slice = decoder_slice(desc, reinterpret_cast<std::uintptr_t>(frame->data[1]), width, height);
        if (texture != pool.Get()) {
            inputs.clear();
            inputs.resize(desc.ArraySize);
            pool = texture;
        }
        if (!inputs[slice]) {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC view{};
            view.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            view.Texture2D.ArraySlice = slice;
            check_hresult(video->CreateVideoProcessorInputView(texture, formats.Get(), &view, &inputs[slice]));
        }
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.InputFrameOrField = count;
        stream.pInputSurface = inputs[slice].Get();
        check_hresult(context->VideoProcessorBlt(processor.Get(), dst.target.Get(), count, 1, &stream));
    }
};

HardwareDecoder::HardwareDecoder(const Device& gpu, unsigned width, unsigned height, unsigned fps)
    : state_(std::make_unique<State>())
{
    if (fps == 0 || width == 0 || height == 0 || width > 4096 || height > 4096 || (width | height) % 2)
        throw std::invalid_argument("Invalid H.264 picture dimensions");
    if (!gpu.device || !gpu.context)
        throw std::invalid_argument("D3D11 decoder requires a device and immediate context");
    state_->width = width;
    state_->height = height;
    state_->open(gpu);
    state_->create_processor(gpu, fps);
}

HardwareDecoder::~HardwareDecoder() = default;
unsigned HardwareDecoder::slice() const { return state_->slice; }
unsigned HardwareDecoder::array_size() const { return static_cast<unsigned>(state_->inputs.size()); }
Micros HardwareDecoder::decoded_us() const { return state_->decoded; }

ID3D11Texture2D* HardwareDecoder::decode(std::span<const std::uint8_t> annexB, std::int64_t pts, bool idr,
                                          std::optional<unsigned> slot)
{
    auto& s = *state_;
    if (s.thread != GetCurrentThreadId())
        throw std::logic_error("Decode on the D3D11 owner thread");
    auto* dst = slot ? &s.destinations.at(*slot) : nullptr;
    if (pts < 0 || annexB.empty() || annexB.size() > std::numeric_limits<int>::max() - AV_INPUT_BUFFER_PADDING_SIZE)
        throw std::invalid_argument("Invalid H.264 packet length or timestamp");
    const auto nals = nal_types(annexB);
    if (!nals.complete(idr) || (!s.count && !idr))
        throw std::invalid_argument("Missing H.264 slice, IDR or parameter sets");
    // av_new_packet supplies FFmpeg's required zero padding beyond the AU.
    check_av(av_new_packet(s.packet, static_cast<int>(annexB.size())), "av_new_packet");
    std::memcpy(s.packet->data, annexB.data(), annexB.size());
    s.packet->pts = s.packet->dts = pts;
    if (nals.idr)
        s.packet->flags |= AV_PKT_FLAG_KEY;
    const int sent = avcodec_send_packet(s.codec, s.packet);
    av_packet_unref(s.packet);
    check_av(sent, "avcodec_send_packet");
    check_av(avcodec_receive_frame(s.codec, s.frame), "Expected one low-delay H.264 picture");
    s.decoded = now_us();
    const AVFrame& f = *s.frame;
    if (f.format != AV_PIX_FMT_D3D11 || !f.hw_frames_ctx || !f.data[0])
        throw std::runtime_error("FFmpeg did not return a D3D11 hardware frame");
    if (f.pts != pts || f.width != static_cast<int>(s.width) || f.height != static_cast<int>(s.height) ||
        f.crop_left || f.crop_top || f.pict_type == AV_PICTURE_TYPE_B || f.decode_error_flags ||
        (f.flags & (AV_FRAME_FLAG_CORRUPT | AV_FRAME_FLAG_INTERLACED)) ||
        nals.idr != bool(f.flags & AV_FRAME_FLAG_KEY))
        throw std::runtime_error("Corrupt, resized, reordered or unexpected H.264 picture");
    if (f.color_range != AVCOL_RANGE_MPEG || f.colorspace != AVCOL_SPC_BT709 ||
        f.color_primaries != AVCOL_PRI_BT709 || f.color_trc != AVCOL_TRC_BT709)
        throw std::runtime_error("Expected BT.709 limited-range H.264");
    if (!s.count)
        startup::mark("first_decode", {}, s.decoded);
    if (dst)
        s.convert(*dst);
    ++s.count;
    // Both decode and blit use the same immediate context. Return the slice to
    // FFmpeg only after the blit into our separate BGRA texture has been issued.
    av_frame_unref(s.frame);
    return dst ? dst->output.Get() : nullptr;
}

} // namespace flux
