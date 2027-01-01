#include "rtc_session.h"
#include "flux_rtc.h"
#include "roi/motion.h"
#include "roi/stream.h"
#include "session/wakeup.h"
#include "video/readback.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <vector>

namespace flux {
namespace {
// run_rtc accepts a function pointer. This test process runs one session.
std::filesystem::path directory;

void replay(const Device& gpu, unsigned fps, std::stop_token stop, roi::Stream& ai,
            const CanvasSnapshot&, const RtcCaptureCallback& onFrame)
{
    constexpr unsigned lead = 180, frames = 4500, last = lead + frames;
    constexpr unsigned pixels = roi::width * roi::height;
    const auto root = std::filesystem::canonical(directory).parent_path().parent_path();
    const auto path = root / "quality/streams/source.nv12";
    if (std::filesystem::file_size(path) != 1ULL * frames * pixels * 3 / 2)
        throw std::runtime_error("Expected the complete 4500-frame NV12 tape");
    std::ifstream tape;
    tape.exceptions(std::ios::badbit | std::ios::failbit);
    tape.open(path, std::ios::binary);
    std::ofstream log;
    log.exceptions(std::ios::badbit | std::ios::failbit);
    log.open(directory / "tape.csv");
    log << "content,frame,source_us\n";

    // The frozen documents have neutral chroma. Expand studio Y to full RGB
    // before the ordinary HostFeed BGRA -> BT.709 NV12 conversion.
    std::array<std::uint32_t, 256> gray{};
    for (unsigned y = 0; y < gray.size(); ++y) {
        const auto value = ((std::clamp(y, 16u, 235u) - 16) * 255 + 109) / 219;
        gray[y] = 0xff000000u | value * 0x010101u;
    }
    std::vector<unsigned char> nv12(pixels * 3 / 2);
    std::vector<std::uint32_t> bgra(pixels);
    auto image = roi::texture(gpu.device.Get(), roi::width, roi::height, DXGI_FORMAT_B8G8R8A8_UNORM,
                              D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    Readback readback(gpu);
    roi::Motion motion;
    Wakeup wake;
    const auto start = now_us();
    Cadence cadence(start, fps);
    for (unsigned content = 1; !stop.stop_requested(); ++content) {
        const unsigned frame = content > lead && content <= last ? content - lead : 0;
        // Reuse picture 1 during setup and picture 4500 until the harness stops.
        if (content == 1 || frame > 1) {
            tape.read(reinterpret_cast<char*>(nv12.data()), nv12.size());
            for (unsigned i = 0; i < pixels; ++i)
                bgra[i] = gray[nv12[i]];
        }
        unsigned layout = content <= lead ? 0 : 381;
        if (frame) {
            const auto index = frame - 1;
            layout = index / 900 * 76 + std::min(index % 900 / 8, 75u) + 1;
        }
        const auto marker = encode_marker(content, 0);
        for (unsigned y = 0; y < strip_height; ++y)
            for (unsigned x = 0; x < strip_width; ++x)
                bgra[y * roi::width + x] = (marker >> (x / cell_width)) & 1 ? gray[235] : gray[16];

        // A missed wall-clock slot never advances the tape index.
        while (!cadence.due(now_us()))
            wake.wait(cadence.deadline() - now_us());
        if (stop.stop_requested())
            break;
        const auto source = now_us();
        if (source - start > 240'000'000)
            throw std::runtime_error("Quality replay timed out");
        gpu.context->UpdateSubresource(image.Get(), 0, nullptr, bgra.data(), roi::width * 4, 0);
        const auto received = now_us();
        const bool sample = ai.sampling();
        if (sample)
            motion.sample(gpu.device.Get(), image.Get());
        const auto id = readback.marker(image.Get()).value;
        if (!id || id->frame != content || id->epoch)
            throw std::runtime_error("Invalid replay texture marker");
        onFrame(image.Get(), content, source, 0, received, sample ? motion.read(layout) : roi::View{layout});
        log << content << ',' << frame << ',' << source << '\n';
        if (content == last + 15) {
            log.flush();
            std::ofstream done;
            done.exceptions(std::ios::badbit | std::ios::failbit);
            done.open(directory / "tape.done");
            done << "complete\n";
            done.close();
        }
    }
    log.close();
}
} // namespace
} // namespace flux

int wmain(int argc, wchar_t** argv)
{
    // Only this diagnostic executable can override the reading key's cap.
    // The normal sender still negotiates it through WebRTC SetParameters.
    unsigned budget = 2'000'000;
    if (argc == 10 && std::wstring_view(argv[8]) == L"--budget-bps") {
        budget = 0;
        for (const wchar_t digit : std::wstring_view(argv[9])) {
            if (digit < L'0' || digit > L'9')
                return 2;
            budget = budget * 10 + (digit - L'0');
            if (budget > FR_MAX_BPS)
                return 2;
        }
        argc -= 2;
    }
    if (argc != 8 || budget < 500'000 || std::wstring_view(argv[1]) != L"--rtc-gpu" || std::wstring_view(argv[3]) != L"30" ||
        std::wstring_view(argv[5]) != L"--snapshot" || std::wstring_view(argv[6]) != L"--ai") {
        std::puts("quality_replay --rtc-gpu NAME 30 DIR --snapshot --ai PLAN [--budget-bps N]");
        return 2;
    }
    flux::directory = argv[4];
    return flux::run_rtc(argc, argv, nullptr, &flux::replay, budget);
}
