#include "video/decoder.h"

#include <cstdio>
#include <limits>
#include <string_view>

using namespace flux;

#define REQUIRE(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (false)

int main()
{
    // Surface validation is independent of hardware availability.
    D3D11_TEXTURE2D_DESC desc{};
    desc.Format = DXGI_FORMAT_NV12;
    desc.Width = 1920;
    desc.Height = 1088;
    desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.ArraySize = 20;
    desc.BindFlags = D3D11_BIND_DECODER;
    REQUIRE(decoder_slice(desc, 0, 1920, 1080) == 0);
    REQUIRE(decoder_slice(desc, 19, 1920, 1080) == 19);
    const auto invalid = [&](std::uintptr_t slice) {
        try {
            decoder_slice(desc, slice, 1920, 1080);
            return false;
        } catch (const std::runtime_error&) {
            return true;
        }
    };
    REQUIRE(invalid(20));
    REQUIRE(invalid(std::numeric_limits<std::uintptr_t>::max()));
    if constexpr (sizeof(std::uintptr_t) > 4)
        REQUIRE(invalid(0x1'0000'0001ULL));
    desc.Height = 1079;
    REQUIRE(invalid(0));
    desc.Height = 1080;
    desc.Width = 1919;
    REQUIRE(invalid(0));
    desc.Width = 1920;
    desc.Format = DXGI_FORMAT_P010;
    REQUIRE(invalid(0));
    desc.Format = DXGI_FORMAT_NV12;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    REQUIRE(invalid(0));
    desc.BindFlags = D3D11_BIND_DECODER;
    desc.ArraySize = 0;
    REQUIRE(invalid(0));

    try {
        HardwareDecoder missingDevice(Device{}, 1280, 720);
        return 1;
    } catch (const std::invalid_argument&) {}
    try {
        HardwareDecoder oddSize(Device{}, 1279, 720);
        return 1;
    } catch (const std::invalid_argument& error) {
        REQUIRE(std::string_view(error.what()).find("dimensions") != std::string_view::npos);
    }
    return 0;
}
