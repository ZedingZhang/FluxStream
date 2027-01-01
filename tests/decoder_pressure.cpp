// Replay the start of a synthetic 30 Hz reading trial, without a desktop or peer.
// Hold the four presentation leases across another decoded picture and verify
// the next P picture against the uninterrupted control, including every pixel.
#include "viewer/rtc_receiver.h"
#include "flux_rtc.h"
#include "video/annex_b.h"
#include "video/decoder.h"

#include <winrt/base.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>

using namespace flux;
using Bytes = std::vector<std::uint8_t>;

namespace {
#define REQUIRE(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

Bytes pixels(const Device& gpu, const FrDecoded& image)
{
    const auto texture = static_cast<ID3D11Texture2D*>(image.texture);
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    REQUIRE(desc.Width == FR_WIDTH && desc.Height == FR_HEIGHT && desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> copy;
    winrt::check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, &copy));
    gpu.context->CopyResource(copy.Get(), texture);
    MappedRead read(gpu, copy.Get(), ReadArea::BgraFrame);
    constexpr unsigned stride = FR_WIDTH * 4;
    Bytes result(FR_HEIGHT * stride);
    for (unsigned i = 0; i < FR_HEIGHT; ++i)
        std::memcpy(result.data() + i * stride, static_cast<const BYTE*>(read.view.pData) + i * read.view.RowPitch, stride);
    return result;
}

Bytes replay(const Device& gpu, std::span<const uint8_t> data, bool pressure)
{
    const auto receiver = make_rtc_receiver(&gpu, 30, nullptr);
    const auto api = receiver->callbacks();
    static constexpr std::array<uint8_t, 5> aud{0, 0, 0, 1, 9};
    constexpr unsigned slots = HardwareDecoder::output_slots;
    std::array<FrDecoded, slots> held{};
    std::array<Bytes, slots> before;
    Bytes last;
    for (unsigned i = 0; i < slots + 2; ++i) {
        REQUIRE(data.size() >= aud.size() && std::ranges::equal(data.first(aud.size()), aud));
        const auto next = std::ranges::search(data.subspan(aud.size()), aud);
        REQUIRE(!next.empty());
        const auto bytes = static_cast<uint32_t>(next.begin() - data.begin());
        const auto idr = nal_types(data.first(bytes)).idr;
        REQUIRE(i != slots + 1 || !idr);
        FrDecoded output{};
        const int status = api.decode_native(api.context, data.data(), bytes, (i + 1) * 3000, idr, &output);
        data = data.subspan(bytes);
        if (pressure && i == slots) {
            REQUIRE(status == FR_DECODE_NO_OUTPUT && !output.texture && receiver->in_use() == slots);
            for (unsigned j = 0; j < slots; ++j)
                REQUIRE(pixels(gpu, held[j]) == before[j]);
            api.release_native(api.context, held[0].slot);
            continue;
        }
        REQUIRE(status == 1 && output.texture);
        if (pressure && i < slots) {
            held[i] = output;
            before[i] = pixels(gpu, output);
            continue;
        }
        if (i == slots + 1) {
            REQUIRE(!pressure || output.slot == held[0].slot);
            last = pixels(gpu, output);
        }
        api.release_native(api.context, output.slot);
    }
    if (pressure)
        for (unsigned j = 1; j < slots; ++j)
            api.release_native(api.context, held[j].slot);
    REQUIRE(!last.empty() && receiver->in_use() == 0 && receiver->dropped() == unsigned(pressure));
    winrt::check_hresult(gpu.device->GetDeviceRemovedReason());
    return last;
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
    try {
        REQUIRE(argc == 2);
        std::ifstream input(std::filesystem::path(argv[1]), std::ios::binary);
        Bytes data(1 << 20);
        input.read(reinterpret_cast<char*>(data.data()), data.size());
        data.resize(static_cast<size_t>(input.gcount()));
        REQUIRE(!data.empty());
        const auto gpu = create_device();
        const auto control = replay(gpu, data, false);
        REQUIRE(replay(gpu, data, true) == control);
        std::puts("Held surfaces unchanged, next P picture matched control, zero outstanding leases.");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Decoder pressure test: %s\n", e.what());
        return 1;
    }
}
