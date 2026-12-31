#include "capture/frame_id.h"
#include "capture/timing.h"
#include "video/annex_b.h"

#include <array>
#include <cstdio>
#include <string_view>

using namespace flux;

#define REQUIRE(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d failed: %s\n", __LINE__, #expr); return 1; } } while (false)

int main(int argc, char** argv)
{
    if (argc != 2)
        return 2;
    const std::string_view test = argv[1];
    if (test == "clock") {
        REQUIRE(ticks_to_us(123456789, 10'000'000) == 12'345'678);
        REQUIRE(ticks_to_us(44'000'000'000'007, 10'000'000) == 4'400'000'000'000);
        REQUIRE(ticks_to_us(10, 3) == 3'333'333);
        try {
            (void)ticks_to_us(42, 0);
            return 1;
        } catch (const std::invalid_argument&) {}
    } else if (test == "scheduler") {
        Cadence cadence(400, 60);
        unsigned count = 0;
        for (int n = 0; n < 1000; ++n)
            count += cadence.due(400 + n * 10'000);
        REQUIRE(count == 600);
        REQUIRE(cadence.deadline() == 10'000'400);
        REQUIRE(cadence.due(30'000'400));
        REQUIRE(!cadence.due(30'000'400));
        REQUIRE(cadence.deadline() == 30'017'067);
        Cadence thirty(0, 30);
        REQUIRE(thirty.due(0));
        REQUIRE(!thirty.due(33333));
        REQUIRE(thirty.due(33334));
    } else if (test == "annex_b") {
        constexpr std::uint8_t key[]{0,0,0,1,0x67,0x64,0,0,1,0x68,0x80,0,0,1,0x65,0x88};
        constexpr std::uint8_t p[]{0,0,1,0x41,0,0,3,1,0x65};
        REQUIRE(nal_types(key).complete(true));
        REQUIRE(!nal_types(key).complete(false));
        REQUIRE(!nal_types(std::span(key).subspan(6)).complete(true));
        REQUIRE(!nal_types(std::span(key).first(14)).complete(true));
        REQUIRE(nal_types(p).complete(false));
        REQUIRE(!nal_types(p).complete(true));
        REQUIRE(!nal_types({}).complete(false));
    } else if (test == "frame_id") {
        REQUIRE(!decode_marker(0));
        constexpr unsigned pitch = strip_width * 4 + 64;
        std::array<std::uint8_t, pitch * strip_height> strip{};
        strip[3] = strip[pitch - 1] = 255; // Nonzero alpha and padding do not count.
        const auto black = sample_marker(strip.data(), pitch);
        REQUIRE(!black.value && black.transition_blank(200, 200));
        REQUIRE(!black.transition_blank(201, 200));
        REQUIRE(!black.transition_blank(0, 0));
        strip[0] = 1;
        const auto corrupt = sample_marker(strip.data(), pitch);
        REQUIRE(!corrupt.value && !corrupt.transition_blank(100, 200));
        const auto pattern = encode_marker(177, 33);
        for (unsigned bit = 0; bit < marker_bits; ++bit)
            strip[pitch * (strip_height / 2) + (bit * cell_width + cell_width / 2) * 4 + 1] =
                (pattern >> bit) & 1 ? 255 : 0;
        const auto sample = sample_marker(strip.data(), pitch);
        REQUIRE(!sample.black && sample.value && sample.value->frame == 177 && sample.value->epoch == 33);
        for (auto id : {0u, 1u, 0xa5320117u, 0xffffffffu}) {
            for (unsigned epoch = 0; epoch < 256; ++epoch) {
                const auto bits = encode_marker(id, static_cast<std::uint8_t>(epoch));
                const auto result = decode_marker(bits);
                REQUIRE(result && result->frame == id && result->epoch == epoch);
                for (unsigned bit = 0; bit < marker_bits; ++bit)
                    REQUIRE(!decode_marker(bits ^ (1ULL << bit)));
            }
        }
    } else {
        return 2;
    }
    return 0;
}
