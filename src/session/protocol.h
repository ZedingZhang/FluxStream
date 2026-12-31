#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace flux {

enum class Kind : std::uint8_t { video = 1, keyframe = 2, stop = 3 };

struct Message {
    Kind kind{};
    std::uint64_t session{};
    std::uint32_t epoch{};
    std::uint64_t frame{}; // Unique submission ID, including replays.
    std::uint32_t content{}, width{}, height{};
    std::int64_t source_us{}, capture_us{}, media_us{};
    bool idr{}, replay{};
    std::vector<std::uint8_t> payload;
};

struct ProtocolError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

namespace wire {
constexpr std::size_t max_payload = 4 * 1024 * 1024;
constexpr std::uint16_t version = 1;
using Header = std::array<std::uint8_t, 64>;

inline void validate(const Message& m, std::size_t length)
{
    if (m.kind == Kind::video) {
        const bool validSize = (m.width == 1280 && m.height == 720) || (m.width == 1920 && m.height == 1080);
        if (!length || length > max_payload || !m.session || !m.frame || !m.content || !validSize ||
            m.source_us < 0 || m.capture_us < 0 || m.media_us < 0)
            throw ProtocolError("Invalid video dimensions, identifiers, timestamp or length");
    } else if ((m.kind != Kind::keyframe && m.kind != Kind::stop) || length || m.session || m.epoch ||
               m.frame || m.content || m.width || m.height || m.source_us || m.capture_us ||
               m.media_us || m.idr || m.replay) {
        throw ProtocolError("Invalid control message");
    }
}

// Little-endian bytes. The leading uint32 is the payload size excluding this header.
inline Header encode(const Message& m)
{
    validate(m, m.payload.size());
    Header h{};
    const auto put = [&](unsigned offset, unsigned bytes, std::uint64_t value) {
        for (unsigned i = 0; i < bytes; ++i)
            h[offset + i] = static_cast<std::uint8_t>(value >> (8 * i));
    };
    put(0, 4, m.payload.size());
    put(4, 2, version);
    h[6] = static_cast<std::uint8_t>(m.kind);
    h[7] = static_cast<std::uint8_t>((m.idr ? 1 : 0) | (m.replay ? 2 : 0));
    put(8, 8, m.session);
    put(16, 4, m.epoch);
    put(20, 8, m.frame);
    put(28, 4, m.content);
    put(32, 4, m.width);
    put(36, 4, m.height);
    put(40, 8, m.source_us);
    put(48, 8, m.capture_us);
    put(56, 8, m.media_us);
    return h;
}

inline Message decode(std::span<const std::uint8_t> h)
{
    if (h.size() != Header{}.size())
        throw ProtocolError("Invalid header length");
    const auto get = [&](unsigned offset, unsigned bytes) {
        std::uint64_t value = 0;
        for (unsigned i = 0; i < bytes; ++i)
            value |= std::uint64_t(h[offset + i]) << (8 * i);
        return value;
    };
    if (get(4, 2) != version || (h[7] & ~3u))
        throw ProtocolError("Unknown protocol version or flags");
    Message m{};
    m.kind = static_cast<Kind>(h[6]);
    m.idr = (h[7] & 1) != 0;
    m.replay = (h[7] & 2) != 0;
    m.session = get(8, 8);
    m.epoch = static_cast<std::uint32_t>(get(16, 4));
    m.frame = get(20, 8);
    m.content = static_cast<std::uint32_t>(get(28, 4));
    m.width = static_cast<std::uint32_t>(get(32, 4));
    m.height = static_cast<std::uint32_t>(get(36, 4));
    m.source_us = static_cast<std::int64_t>(get(40, 8));
    m.capture_us = static_cast<std::int64_t>(get(48, 8));
    m.media_us = static_cast<std::int64_t>(get(56, 8));
    const auto length = static_cast<std::size_t>(get(0, 4));
    validate(m, length);
    m.payload.resize(length);
    return m;
}
} // namespace wire
} // namespace flux
