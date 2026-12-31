#pragma once

#include <cstdint>
#include <memory>
#include <span>

namespace flux {

// Software comparison mode. Each access unit produces one 1080p I420 picture.
class RtcDecoder {
public:
    RtcDecoder();
    ~RtcDecoder();

    // Timestamp is in 90 kHz RTP ticks. IDRs include SPS and PPS.
    void decode(std::span<const std::uint8_t> annexB, std::int64_t timestamp,
                std::uint8_t* y, int stride_y, std::uint8_t* u, int stride_u,
                std::uint8_t* v, int stride_v);

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace flux
