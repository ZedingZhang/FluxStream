#include "encode_lab.h"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <winrt/base.h>

namespace flux {
namespace {
namespace fs = std::filesystem;
constexpr unsigned blocks = 120 * 68; // QP maps are always 1080p.

std::ifstream open_input(const fs::path& path, std::uint64_t expected)
{
    if (!fs::is_regular_file(path) || fs::file_size(path) != expected)
        throw std::invalid_argument("Missing or incorrectly sized " + path.filename().string());
    std::ifstream input;
    input.exceptions(std::ios::badbit | std::ios::failbit);
    input.open(path, std::ios::binary);
    return input;
}
} // namespace

void quality_encode(const fs::path& directory, std::wstring_view mode, unsigned bitrate,
                    unsigned frames, unsigned fps, unsigned height)
{
    if (!(fps == 30 && height == 1080) &&
        !(mode == L"plain" && fps == 60 && (height == 720 || height == 1080)))
        throw std::invalid_argument("Expected 1080p30 or plain 720p60/1080p60");
    const unsigned width = height == 720 ? 1280 : 1920;
    const unsigned frameBytes = width * height * 3 / 2;
    const bool mapped = mode == L"sobel" || mode == L"oracle" || mode == L"roi";
    if (!mapped && mode != L"plain" && mode != L"aq")
        throw std::invalid_argument("Expected plain, aq, sobel, oracle or roi");
    if (bitrate < 500'000 || bitrate > 8'000'000 || !frames)
        throw std::invalid_argument("Expected 500000 to 8000000 bps and a positive frame count");
    if (!fs::is_directory(directory))
        throw std::invalid_argument("Missing quality trial directory");
    const auto trial = fs::canonical(directory);
    for (const auto name : {"video.h264", "video.csv", "video.json"}) {
        if (fs::exists(trial / name))
            throw std::invalid_argument("Quality trial outputs already exist");
    }

    // Every trial reads the same tightly packed Y plane and interleaved UV
    // plane. Validate inputs before starting NVENC or creating any output.
    const auto root = trial.parent_path();
    auto source = open_input(root / "source.nv12", std::uint64_t{frames} * frameBytes);
    std::ifstream maps;
    std::array<std::int8_t, blocks> qp{};
    if (mapped) {
        maps = open_input(root / (std::wstring(mode) + L".qp"), std::uint64_t{frames} * blocks);
        for (unsigned i = 0; i < frames; ++i) {
            maps.read(reinterpret_cast<char*>(qp.data()), qp.size());
            if (std::any_of(qp.begin(), qp.end(), [](auto d) { return d < -51 || d > 0; }))
                throw std::invalid_argument("Quality QP delta outside [-51, 0]");
        }
        maps.seekg(0);
    }

    const auto gpu = create_device();
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = desc.MipLevels = desc.ArraySize = 1;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    winrt::check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, &texture));
    const EncoderConfig config{.width = width, .height = height, .bitrate = bitrate, .fps = fps,
                               .qpMap = mapped, .spatialAq = mode == L"aq"};
    EncodedStream stream(gpu, trial / "video", config, desc.Format);
    std::vector<char> pixels(frameBytes);
    const auto start = now_us();
    for (unsigned i = 0; i < frames; ++i) {
        source.read(pixels.data(), pixels.size());
        if (mapped)
            maps.read(reinterpret_cast<char*>(qp.data()), qp.size());
        const auto received = now_us();
        gpu.context->UpdateSubresource(texture.Get(), 0, nullptr, pixels.data(), width, 0);
        stream.send(texture.Get(), i + 1, received, i == 0, {qp.data(), mapped ? blocks : 0u});
    }
    stream.finish(0, now_us() - start);
}

} // namespace flux
