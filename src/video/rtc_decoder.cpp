#include "rtc_decoder.h"
#include "annex_b.h"

#include <cstring>
#include <format>
#include <limits>
#include <stdexcept>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
}

namespace flux {
namespace {
constexpr int width = 1920, height = 1080;

void check_av(int status, const char* operation)
{
    if (status < 0) {
        char message[AV_ERROR_MAX_STRING_SIZE]{};
        av_strerror(status, message, sizeof(message));
        throw std::runtime_error(std::format("{}: {} ({})", operation, message, status));
    }
}

struct State {
    AVCodecContext* codec = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();

    ~State()
    {
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&codec);
    }
};

class SoftwareDecoder final : public RtcDecoder {
public:
    SoftwareDecoder();
    void decode(std::span<const std::uint8_t> annexB, std::int64_t timestamp,
                std::uint8_t* y, int stride_y, std::uint8_t* u, int stride_u,
                std::uint8_t* v, int stride_v) override;

private:
    State state_;
};

SoftwareDecoder::SoftwareDecoder()
{
    const auto h264 = avcodec_find_decoder_by_name("h264");
    if (!h264)
        throw std::runtime_error("FFmpeg software H.264 decoder unavailable");
    auto& s = state_;
    s.codec = avcodec_alloc_context3(h264);
    if (!s.codec || !s.packet || !s.frame)
        throw std::bad_alloc();
    s.codec->thread_count = 1;
    s.codec->thread_type = 0;
    s.codec->flags |= AV_CODEC_FLAG_LOW_DELAY;
    s.codec->err_recognition = AV_EF_EXPLODE;
    s.codec->pkt_timebase = {1, 90'000};
    s.codec->max_pixels = width * ((height + 15) & ~15);
    check_av(avcodec_open2(s.codec, h264, nullptr), "avcodec_open2");
}

void SoftwareDecoder::decode(std::span<const std::uint8_t> annexB, std::int64_t timestamp,
                             std::uint8_t* y, int stride_y, std::uint8_t* u, int stride_u,
                             std::uint8_t* v, int stride_v)
{
    if (!y || !u || !v || stride_y < width || stride_u < width / 2 || stride_v < width / 2)
        throw std::invalid_argument("Invalid 1080p I420 output planes");
    if (timestamp < 0 || annexB.empty() ||
        annexB.size() > std::numeric_limits<int>::max() - AV_INPUT_BUFFER_PADDING_SIZE)
        throw std::invalid_argument("Invalid H.264 packet length or timestamp");
    const auto nals = nal_types(annexB);
    if (!nals.complete(nals.idr))
        throw std::invalid_argument("Missing H.264 slice or parameter sets");

    auto& s = state_;
    // WebRTC's buffer need not have FFmpeg's required zero padding.
    check_av(av_new_packet(s.packet, static_cast<int>(annexB.size())), "av_new_packet");
    std::memcpy(s.packet->data, annexB.data(), annexB.size());
    s.packet->pts = s.packet->dts = timestamp;
    if (nals.idr)
        s.packet->flags |= AV_PKT_FLAG_KEY;
    const int sent = avcodec_send_packet(s.codec, s.packet);
    av_packet_unref(s.packet);
    check_av(sent, "avcodec_send_packet");
    check_av(avcodec_receive_frame(s.codec, s.frame), "Expected one low-delay H.264 picture");
    const auto& f = *s.frame;
    if (f.format != AV_PIX_FMT_YUV420P || f.width != width || f.height != height ||
        f.pts != timestamp || f.pict_type == AV_PICTURE_TYPE_B || f.decode_error_flags ||
        (f.flags & (AV_FRAME_FLAG_CORRUPT | AV_FRAME_FLAG_INTERLACED)))
        throw std::runtime_error("Expected an intact, in-order 1080p I420 picture");

    std::uint8_t* planes[4]{y, u, v};
    const int strides[4]{stride_y, stride_u, stride_v};
    av_image_copy(planes, strides, f.data, f.linesize, AV_PIX_FMT_YUV420P, width, height);
    av_frame_unref(s.frame);
}

} // namespace

std::unique_ptr<RtcDecoder> make_rtc_decoder()
{
    return std::make_unique<SoftwareDecoder>();
}

} // namespace flux
