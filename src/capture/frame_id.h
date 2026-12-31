#pragma once

#include <cstdint>
#include <optional>

namespace flux {

struct Marker {
    std::uint32_t frame;
    std::uint8_t epoch;
};

inline constexpr unsigned marker_bits = 48;
inline constexpr unsigned cell_width = 6;
inline constexpr unsigned strip_width = marker_bits * cell_width;
inline constexpr unsigned strip_height = 8;

// LSB first: 32 frame bits, 8 layout bits and CRC-8. A blank strip must fail.
constexpr std::uint64_t encode_marker(std::uint32_t frame, std::uint8_t epoch)
{
    const auto payload = frame | (std::uint64_t{epoch} << 32);
    std::uint8_t crc = 0xff;
    for (unsigned byte = 0; byte < 5; ++byte) {
        crc ^= static_cast<std::uint8_t>(payload >> (8 * byte));
        for (int i = 0; i < 8; ++i)
            crc = static_cast<std::uint8_t>((crc << 1) ^ ((crc & 0x80) ? 0x07 : 0));
    }
    return payload | (std::uint64_t{crc} << 40);
}

constexpr std::optional<Marker> decode_marker(std::uint64_t bits)
{
    const Marker result{static_cast<std::uint32_t>(bits), static_cast<std::uint8_t>(bits >> 32)};
    if (encode_marker(result.frame, result.epoch) != bits)
        return std::nullopt;
    return result;
}

struct MarkerSample {
    std::optional<Marker> value;
    bool black;

    bool transition_blank(std::int64_t received, std::int64_t deadline) const
    {
        return black && deadline != 0 && received <= deadline;
    }
};

// Sample the centre of each cell. Check the entire RGB strip before declaring
// it empty, including pixels outside the sampled row but excluding row padding.
inline MarkerSample sample_marker(const std::uint8_t* bgra, unsigned pitch)
{
    const auto row = bgra + pitch * (strip_height / 2);
    std::uint64_t bits = 0;
    for (unsigned i = 0; i < marker_bits; ++i) {
        if (row[(i * cell_width + cell_width / 2) * 4 + 1] > 127)
            bits |= 1ULL << i;
    }
    if (bits)
        return {decode_marker(bits), false};
    for (unsigned y = 0; y < strip_height; ++y) {
        const auto pixels = bgra + pitch * y;
        for (unsigned x = 0; x < strip_width * 4; x += 4) {
            if (pixels[x] || pixels[x + 1] || pixels[x + 2])
                return {std::nullopt, false};
        }
    }
    return {std::nullopt, true};
}

} // namespace flux
