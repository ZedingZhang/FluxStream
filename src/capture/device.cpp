#include "device.h"
#include "session/startup.h"

#include <dxgi1_6.h>
#include <winrt/base.h>

#include <bit>
#include <cstdint>
#include <cstdio>
#include <format>
#include <stdexcept>
#include <string>

namespace flux {
using Microsoft::WRL::ComPtr;

MappedRead::MappedRead(const Device& gpu, ID3D11Texture2D* input, ReadArea area)
    : context_(gpu.context.Get()), texture_(input)
{
    D3D11_TEXTURE2D_DESC desc{};
    input->GetDesc(&desc);
    winrt::check_hresult(context_->Map(input, 0, D3D11_MAP_READ, 0, &view));
    // Count logical bytes exposed to the reader, excluding row padding.
    const auto pixels = std::uint64_t(desc.Width) * desc.Height;
    auto& reads = *gpu.reads;
    if (area == ReadArea::Marker) {
        ++reads.markers;
        reads.markerBytes += pixels * 4;
    } else {
        ++reads.frames;
        reads.frameBytes += area == ReadArea::Nv12Frame ? pixels * 3 / 2 :
                            pixels * (area == ReadArea::LumaPlane ? 1 : 4);
    }
}

namespace {

// Escape UTF-16 code units so redirected JSON is independent of the console code page.
std::string json_text(const wchar_t* text)
{
    std::string value;
    for (; *text; ++text) {
        const auto c = static_cast<unsigned>(*text);
        if (c < 0x20 || c > 0x7e || c == '"' || c == '\\')
            value += std::format("\\u{:04x}", c);
        else
            value += static_cast<char>(c);
    }
    return value;
}

struct NvencDriver {
    const char* status;
    std::string version_json = "null";
};

NvencDriver probe_nvenc_driver()
{
    // A driver version query cannot establish encode capability on a particular adapter.
    const auto dll = LoadLibraryExW(L"nvEncodeAPI64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll)
        return {"dll_unavailable"};
    using GetMaxVersion = int (WINAPI*)(std::uint32_t*);
    const auto query = std::bit_cast<GetMaxVersion>(GetProcAddress(dll, "NvEncodeAPIGetMaxSupportedVersion"));
    std::uint32_t version = 0;
    const bool success = query && query(&version) == 0;
    FreeLibrary(dll);
    if (!query)
        return {"entry_unavailable"};
    if (!success)
        return {"query_failed"};
    return {"ok", std::format("\"{}.{}\"", version >> 4, version & 0xf)};
}

bool supports_h264_nv12(const Device& gpu)
{
    ComPtr<ID3D11VideoDevice> video;
    if (FAILED(gpu.device.As(&video)))
        return false;
    for (const auto* profile : {&D3D11_DECODER_PROFILE_H264_VLD_NOFGT,
                                &D3D11_DECODER_PROFILE_H264_VLD_FGT,
                                &D3D11_DECODER_PROFILE_H264_VLD_WITHFMOASO_NOFGT}) {
        BOOL supported = FALSE;
        if (SUCCEEDED(video->CheckVideoDecoderFormat(profile, DXGI_FORMAT_NV12, &supported)) && supported)
            return true;
    }
    return false;
}

} // namespace

Device create_device()
{
    ComPtr<IDXGIFactory6> factory;
    const auto result = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(result)) {
        startup::failure("dxgi_factory", result);
        throw std::runtime_error("Unable to create DXGI 1.6 factory");
    }

    constexpr UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    constexpr UINT nvidia = 0x10de;
    bool attempted = false;
    for (bool prefer_nvidia : {true, false}) {
        for (UINT i = 0; ; ++i) {
            ComPtr<IDXGIAdapter1> adapter;
            const HRESULT hr = factory->EnumAdapterByGpuPreference(
                i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
            if (hr == DXGI_ERROR_NOT_FOUND)
                break;
            if (FAILED(hr)) {
                startup::failure("dxgi_enumerate", hr);
                throw std::runtime_error("Unable to enumerate DXGI adapters");
            }

            DXGI_ADAPTER_DESC1 desc{};
            const auto described = adapter->GetDesc1(&desc);
            if (FAILED(described)) {
                startup::failure(std::format("dxgi_descriptor_{}_{}", i, prefer_nvidia ? 1 : 2), described);
                continue;
            }
            if ((desc.Flags & (DXGI_ADAPTER_FLAG_SOFTWARE | DXGI_ADAPTER_FLAG_REMOTE)) ||
                (desc.VendorId == nvidia) != prefer_nvidia)
                continue;

            Device gpu;
            const HRESULT created = D3D11CreateDevice(
                adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, nullptr, 0,
                D3D11_SDK_VERSION, &gpu.device, nullptr, &gpu.context);
            if (SUCCEEDED(created))
                return gpu;
            // Keep each failure even if another adapter subsequently succeeds.
            attempted = true;
            startup::failure(std::format("d3d11_create_{}", i), created);
        }
    }
    if (!attempted)
        startup::mark("no_eligible_adapter");
    throw std::runtime_error("No local hardware D3D11 adapter with BGRA and video support");
}

void print_diagnostics(const Device& gpu, bool wgc_supported)
{
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (!gpu.device || FAILED(gpu.device.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) ||
        FAILED(adapter->GetDesc(&desc)))
        throw std::runtime_error("Unable to identify the selected D3D11 adapter");

    const auto driver = probe_nvenc_driver();
    const auto json = std::format(
        "{{\"adapter_name\":\"{}\",\"adapter_luid\":\"0x{:08x}{:08x}\",\"vendor_id\":{},"
        "\"wgc_supported\":{},\"d3d11va_h264_nv12\":{},\"nvenc_driver_api_max\":{},"
        "\"nvenc_driver_status\":\"{}\",\"nvenc_h264_encode_tested\":false}}",
        json_text(desc.Description), static_cast<DWORD>(desc.AdapterLuid.HighPart),
        desc.AdapterLuid.LowPart, desc.VendorId, wgc_supported, supports_h264_nv12(gpu),
        driver.version_json, driver.status);
    std::puts(json.c_str());
}

} // namespace flux
