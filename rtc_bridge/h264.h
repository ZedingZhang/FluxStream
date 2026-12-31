#pragma once
#include "flux_rtc.h"
#include "api/video_codecs/video_decoder_factory.h"
#include "api/video_codecs/video_encoder_factory.h"
#include "api/video/video_frame_buffer.h"

#include <atomic>
#include <memory>
#include <span>
#include <string_view>

namespace flux_rtc {

// Signaling, capture and the two codec queues share counters, never a peer.
struct H264 {
    explicit H264(FrH264 backend) : backend(backend) {}
    const FrH264 backend;
    std::atomic<const char*> failure{nullptr};
    std::atomic_bool resume{};
    std::atomic<uint32_t> budget{FR_MAX_BPS}, applied{}, rates{}, frames{}, idrs{}, reads{}, scaled{};
};

using Stream = std::shared_ptr<H264>;
webrtc::scoped_refptr<webrtc::VideoFrameBuffer> wrap_texture(Stream stream, FrTexture frame);
std::unique_ptr<webrtc::VideoEncoderFactory> encoder_factory(Stream stream);
std::unique_ptr<webrtc::VideoDecoderFactory> decoder_factory(Stream stream);
bool supported_h264(const webrtc::SdpVideoFormat& format);
bool valid_fmtp(std::string_view parameters);
bool valid_unit(std::span<const uint8_t> bytes, bool idr);

} // namespace flux_rtc
