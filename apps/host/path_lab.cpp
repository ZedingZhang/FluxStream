#include "path_lab.h"
#include "canvas.h"
#include "encode_lab.h"

#include <bit>
#include <format>
#include <winrt/base.h>

namespace flux {
namespace {
constexpr unsigned width = 1920, height = 1080, fps = 60;
constexpr unsigned warm = 30 * fps, measured = 120 * fps;

Micros process_us()
{
    FILETIME creation, exit, kernel, user;
    winrt::check_bool(GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user));
    return (std::bit_cast<Micros>(kernel) + std::bit_cast<Micros>(user)) / 10;
}
} // namespace

void path_lab(const Device& gpu, const std::filesystem::path& directory, std::wstring_view mode, unsigned seed)
{
    if (mode != L"cpu" && mode != L"bgra" && mode != L"nv12")
        throw std::invalid_argument("Expected cpu, bgra or nv12");
    if (!std::filesystem::create_directory(directory))
        throw std::invalid_argument("Path trial directory already exists");

    Canvas canvas;
    auto page = bgra_surface(gpu, width, height);
    auto image = bgra_surface(gpu, width, height);
    Microsoft::WRL::ComPtr<IDXGISurface> surface;
    winrt::check_hresult(page.As(&surface));
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging, upload;
    std::optional<ColorConverter> convert;
    if (mode == L"cpu") {
        D3D11_TEXTURE2D_DESC desc{};
        image->GetDesc(&desc);
        desc.BindFlags = 0;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        winrt::check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, &staging));
        upload = bgra_surface(gpu, width, height);
    } else if (mode == L"nv12") {
        convert.emplace(gpu, width, height, fps);
    }

    // One outstanding frame, as in the W02 serial probes. No warm-up tail
    // can enter the measured CPU interval or inflate the next frame's latency.
    const EncoderConfig config{.width = width, .height = height, .bitrate = 8'000'000,
                               .fps = fps, .async = false, .bgra = !convert};
    EncodedStream stream(gpu, directory / "video", config,
                         convert ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM);
    Micros start{}, cpu{};
    ReadTotals initial;
    std::uint64_t uploaded = 0;
    for (unsigned i = 0; i < warm + measured; ++i) {
        if (i == warm) {
            initial = *gpu.reads;
            uploaded = 0;
            cpu = process_us();
            start = now_us();
        }
        canvas.render(surface.Get(), i + 1, 0, seed);
        // Scroll only the body. Keep the W02 marker and 16 swatches fixed.
        constexpr unsigned top = 108, bottom = 990;
        const unsigned shift = i * 5 % (bottom - top);
        gpu.context->CopyResource(image.Get(), page.Get());
        if (shift) {
            const D3D11_BOX first{0, top + shift, 0, width, bottom, 1};
            const D3D11_BOX last{0, top, 0, width, top + shift, 1};
            gpu.context->CopySubresourceRegion(image.Get(), 0, 0, top, 0, page.Get(), 0, &first);
            gpu.context->CopySubresourceRegion(image.Get(), 0, 0, bottom - shift, 0, page.Get(), 0, &last);
        }
        const auto received = now_us();
        auto input = image.Get();
        if (staging) {
            gpu.context->CopyResource(staging.Get(), input);
            const MappedRead read(gpu, staging.Get(), ReadArea::BgraFrame);
            input = upload.Get();
            gpu.context->UpdateSubresource(input, 0, nullptr, read.view.pData, read.view.RowPitch, 0);
            uploaded += width * height * 4;
        } else if (convert) {
            input = convert->convert(input);
        }
        stream.send(input, i + 1, received, i == 0);
    }
    const auto elapsed = now_us() - start;
    const auto cpuTime = process_us() - cpu;
    const auto reads = gpu.reads->since(initial);
    stream.finish(0, elapsed);
    std::ofstream log;
    log.exceptions(std::ios::badbit | std::ios::failbit);
    log.open(directory / "path.json");
    log << std::format(
        "{{\"mode\":\"{}\",\"seed\":{},\"warmup_frames\":{},\"frames\":{},\"cpu_us\":{},"
        "\"logical_cpus\":{},\"readbacks\":{},\"readback_bytes\":{},\"upload_bytes\":{}}}\n",
        winrt::to_string(mode), seed, warm, measured, cpuTime, GetActiveProcessorCount(ALL_PROCESSOR_GROUPS),
        reads.frames, reads.frameBytes, uploaded);
    log.close();
}

} // namespace flux
