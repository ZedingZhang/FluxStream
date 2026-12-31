#pragma once

#include <cstdint>
#include <memory>
#include <span>

namespace flux {

// Viewer supplies this factory to the shared session. Host does not link
// the decoder runtime. Each access unit produces one 1080p I420 picture.
class RtcDecoder {
public:
    virtual ~RtcDecoder() = default;

    // Timestamp is in 90 kHz RTP ticks. IDRs include SPS and PPS.
    virtual void decode(std::span<const std::uint8_t> annexB, std::int64_t timestamp,
                        std::uint8_t* y, int stride_y, std::uint8_t* u, int stride_u,
                        std::uint8_t* v, int stride_v) = 0;
};

std::unique_ptr<RtcDecoder> make_rtc_decoder();
using RtcDecoderFactory = decltype(&make_rtc_decoder);

} // namespace flux
