#include "h264.h"

#include "api/make_ref_counted.h"
#include "api/video/i420_buffer.h"
#include "api/video/video_timing.h"
#include "common_video/h264/h264_common.h"
#include "common_video/h264/sps_parser.h"
#include "modules/video_coding/include/video_codec_interface.h"
#include "modules/video_coding/include/video_error_codes.h"

#include <algorithm>
#include <utility>

namespace flux_rtc {
namespace {
using namespace webrtc;

// 120 x 68 macroblocks per frame need High Level 4.2 at 60 fps.
const char* profile_level(uint32_t fps)
{
    return fps == 60 ? "64002a" : "640028";
}

SdpVideoFormat format(uint32_t fps)
{
    return SdpVideoFormat("H264", {{"profile-level-id", profile_level(fps)}, {"packetization-mode", "1"}});
}

} // namespace

bool supported_h264(const webrtc::SdpVideoFormat& value, uint32_t fps)
{
    if (value.name != "H264" || (fps != 30 && fps != 60))
        return false;
    const auto expected = format(fps);
    for (const auto& [key, entry] : expected.parameters) {
        const auto it = value.parameters.find(key);
        if (it == value.parameters.end() || it->second != entry)
            return false;
    }
    return true;
}

namespace {
FrPlanes planes(I420Buffer& buffer)
{
    return {buffer.MutableDataY(), buffer.MutableDataU(), buffer.MutableDataV(),
            buffer.StrideY(), buffer.StrideU(), buffer.StrideV()};
}

class Texture : public VideoFrameBuffer {
public:
    Texture(Stream stream, FrTexture frame) : stream(std::move(stream)), frame(frame) {}
    Texture(Stream stream, FrDecoded decoded) : stream(std::move(stream)), decoded(decoded) {}
    ~Texture() override
    {
        const auto& backend = stream->backend;
        if (decoded.texture)
            backend.release_native(backend.context, decoded.slot);
        else
            backend.release(backend.context, frame.slot);
    }
    Type type() const override { return Type::kNative; }
    int width() const override { return FR_WIDTH; }
    int height() const override { return FR_HEIGHT; }

    scoped_refptr<I420BufferInterface> ToI420() override
    {
        ++stream->reads;
        if (stream->backend.hardware) {
            stream->failure = "unexpected_i420";
            return nullptr;
        }
        auto buffer = I420Buffer::Create(width(), height());
        auto out = planes(*buffer);
        if (!stream->backend.read(stream->backend.context, &frame, &out)) {
            stream->failure = "native_read_failed";
            return nullptr;
        }
        return buffer;
    }

    scoped_refptr<VideoFrameBuffer> CropAndScale(int x, int y, int w, int h, int ow, int oh) override
    {
        ++stream->scaled;
        if (stream->backend.hardware) {
            stream->failure = "unexpected_scale";
            return nullptr;
        }
        return VideoFrameBuffer::CropAndScale(x, y, w, h, ow, oh);
    }

    const Stream stream;
    const FrTexture frame{};
    const FrDecoded decoded{};
};

class Encoder final : public VideoEncoder {
public:
    explicit Encoder(Stream stream) : stream(std::move(stream)) {}
    EncoderInfo GetEncoderInfo() const override
    {
        EncoderInfo result;
        result.implementation_name = "FluxStream NVENC";
        result.supports_native_handle = true;
        result.is_hardware_accelerated = true;
        // Keep M161's default overuse sampler running. Block resolution
        // adaptation through the sender parameters.
        result.scaling_settings = ScalingSettings::kOff;
        result.has_trusted_rate_controller = true;
        return result;
    }
    int InitEncode(const VideoCodec* codec, const Settings&) override
    {
        if (!codec || codec->codecType != kVideoCodecH264 || codec->width != FR_WIDTH ||
            codec->height != FR_HEIGHT || codec->maxFramerate > stream->fps || codec->numberOfSimulcastStreams > 1)
            return fail("h264_unsupported_settings");
        allocation = codec->startBitrate * 1000;
        dropNext = false;
        key = true;
        return WEBRTC_VIDEO_CODEC_OK;
    }
    int32_t RegisterEncodeCompleteCallback(EncodedImageCallback* cb) override
    {
        callback = cb;
        return WEBRTC_VIDEO_CODEC_OK;
    }
    int32_t Release() override
    {
        callback = nullptr;
        allocation = 0;
        dropNext = false;
        return WEBRTC_VIDEO_CODEC_OK;
    }
    void SetRates(const RateControlParameters& rates) override
    {
        // Coalesce repeated allocations until the next picture. An intervening
        // zero must still invalidate the prediction chain on resume.
        ++stream->rates;
        // A missing unadjusted target differs from an explicit zero for
        // our single layer, even if an older adjusted allocation remains.
        const auto& target = rates.target_bitrate;
        const bool disabled = target.HasBitrate(0, 0) && !target.GetBitrate(0, 0);
        allocation = disabled ? 0 : rates.bitrate.get_sum_bps();
        if (!allocation)
            key = true;
    }
    int32_t Encode(const VideoFrame& frame, const std::vector<VideoFrameType>* types) override
    {
        if (!callback)
            return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
        const auto requested = types && !types->empty() && types->front() == VideoFrameType::kVideoFrameKey;
        const auto budget = stream->budget.load();
        const auto target = std::min(budget, allocation);
        if (std::exchange(dropNext, false) || !target || (types && !types->empty() && types->front() == VideoFrameType::kEmptyFrame)) {
            key = key || requested || !target;
            callback->OnFrameDropped(frame.rtp_timestamp(), 0, true);
            return WEBRTC_VIDEO_CODEC_OK;
        }
        const auto buffer = frame.video_frame_buffer();
        // The only native input to this private factory is wrap_texture().
        if (buffer->type() != VideoFrameBuffer::Type::kNative ||
            buffer->width() != FR_WIDTH || buffer->height() != FR_HEIGHT)
            return fail("non_native_input");
        const auto& texture = static_cast<const Texture&>(*buffer);
        if (texture.stream != stream || !texture.frame.texture || !stream->backend.encode)
            return fail("invalid_source_texture");
        if (stream->resume.exchange(false))
            key = true;
        FrEncode input{frame.rtp_timestamp(), budget, allocation, target, requested, requested || key};
        FrUnit result{};
        const int encoded = stream->backend.encode(stream->backend.context, &texture.frame, &input, &result);
        if (encoded != 1)
            return fail(encoded == FR_REPORT_IO ? "report_io" : "nvenc_submit_failed");
        if (!result.data || (input.force_idr && !result.idr) ||
            !valid_unit({result.data, result.size}, result.idr, stream->fps))
            return fail("h264_invalid_output");

        EncodedImage image;
        image.SetEncodedData(EncodedImageBuffer::Create(result.data, result.size));
        image.SetRtpTimestamp(input.rtp);
        image.capture_time_ms_ = frame.render_time_ms();
        image.ntp_time_ms_ = frame.ntp_time_ms();
        image._encodedWidth = FR_WIDTH;
        image._encodedHeight = FR_HEIGHT;
        image.SetFrameType(result.idr ? VideoFrameType::kVideoFrameKey : VideoFrameType::kVideoFrameDelta);
        image.qp_ = result.qp;
        if (stream->backend.hardware)
            image.SetPlayoutDelay(VideoPlayoutDelay::Minimal());
        CodecSpecificInfo info;
        info.codecType = kVideoCodecH264;
        info.codecSpecific.H264 = {H264PacketizationMode::NonInterleaved, kNoTemporalIdx, false, !!result.idr};
        const auto delivery = callback->OnEncodedImage(image, &info);
        if (delivery.error != EncodedImageCallback::Result::OK)
            return fail("h264_callback_failed");
        dropNext = delivery.drop_next_frame;
        key = false;
        stream->applied = target;
        ++stream->frames;
        if (result.idr)
            ++stream->idrs;
        return WEBRTC_VIDEO_CODEC_OK;
    }

private:
    int fail(const char* reason)
    {
        stream->failure = reason;
        return WEBRTC_VIDEO_CODEC_ERROR;
    }
    const Stream stream;
    EncodedImageCallback* callback = nullptr;
    uint32_t allocation = 0;
    bool key = true, dropNext = false;
};

class Decoder final : public VideoDecoder {
public:
    explicit Decoder(Stream stream) : stream(std::move(stream)) {}
    DecoderInfo GetDecoderInfo() const override
    {
        if (stream->backend.hardware)
            return {"FluxStream D3D11VA", true};
        return {"FluxStream FFmpeg", false};
    }
    bool Configure(const Settings& settings) override { return settings.codec_type() == kVideoCodecH264; }
    int32_t RegisterDecodeCompleteCallback(DecodedImageCallback* cb) override
    {
        callback = cb;
        return WEBRTC_VIDEO_CODEC_OK;
    }
    int32_t Release() override
    {
        callback = nullptr;
        return WEBRTC_VIDEO_CODEC_OK;
    }
    int32_t Decode(const EncodedImage& image, int64_t) override
    {
        if (!callback)
            return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
        if (!image.size() || image.size() > UINT32_MAX)
            return fail("h264_invalid_input");
        const auto size = static_cast<uint32_t>(image.size());
        const auto& backend = stream->backend;
        scoped_refptr<VideoFrameBuffer> buffer;
        if (backend.hardware) {
            if (!backend.decode_native || !backend.release_native ||
                !valid_unit({image.data(), size}, image.IsKey(), stream->fps))
                return fail("h264_invalid_input");
            FrDecoded surface{};
            const auto status = backend.decode_native(backend.context, image.data(), size, image.RtpTimestamp(),
                                                       image.IsKey(), &surface);
            if (status == FR_DECODE_NO_OUTPUT) {
                // The decoder consumed this reference picture. No buffer
                // reached the sink, and the next delta is still decodable.
                ++stream->frames;
                if (image.IsKey())
                    ++stream->idrs;
                return WEBRTC_VIDEO_CODEC_NO_OUTPUT;
            }
            if (status != 1)
                return fail(status == FR_REPORT_IO ? "report_io" : "d3d11va_decode_failed");
            if (!surface.texture) {
                backend.release_native(backend.context, surface.slot);
                return fail("d3d11va_missing_surface");
            }
            surface.rtp = image.RtpTimestamp();
            buffer = make_ref_counted<Texture>(stream, surface);
        } else {
            auto yuv = I420Buffer::Create(FR_WIDTH, FR_HEIGHT);
            auto out = planes(*yuv);
            if (!backend.decode || !backend.decode(backend.context, image.data(), size, image.RtpTimestamp(), &out))
                return fail("ffmpeg_decode_failed");
            buffer = std::move(yuv);
        }
        auto frame = VideoFrame::Builder().set_video_frame_buffer(std::move(buffer))
                         .set_rtp_timestamp(image.RtpTimestamp()).build();
        callback->Decoded(frame);
        ++stream->frames;
        if (image.IsKey())
            ++stream->idrs;
        return WEBRTC_VIDEO_CODEC_OK;
    }

private:
    int fail(const char* reason)
    {
        stream->failure = reason;
        return WEBRTC_VIDEO_CODEC_ERROR;
    }
    const Stream stream;
    DecodedImageCallback* callback = nullptr;
};

class Encoders final : public VideoEncoderFactory {
public:
    explicit Encoders(Stream value) : stream(std::move(value)) {}
    std::vector<SdpVideoFormat> GetSupportedFormats() const override { return {format(stream->fps)}; }
    std::unique_ptr<VideoEncoder> Create(const Environment&, const SdpVideoFormat& codec) override
    {
        return supported_h264(codec, stream->fps) ? std::make_unique<Encoder>(stream) : nullptr;
    }
private:
    const Stream stream;
};

class Decoders final : public VideoDecoderFactory {
public:
    explicit Decoders(Stream value) : stream(std::move(value)) {}
    std::vector<SdpVideoFormat> GetSupportedFormats() const override { return {format(stream->fps)}; }
    std::unique_ptr<VideoDecoder> Create(const Environment&, const SdpVideoFormat& codec) override
    {
        return supported_h264(codec, stream->fps) ? std::make_unique<Decoder>(stream) : nullptr;
    }
private:
    const Stream stream;
};
} // namespace

bool valid_fmtp(std::string_view params, uint32_t fps)
{
    constexpr std::string_view profile_field = "profile-level-id=";
    if (fps != 30 && fps != 60)
        return false;
    bool profile = false, mode = false;
    while (!params.empty()) {
        while (params.starts_with(' '))
            params.remove_prefix(1);
        const auto pos = params.find(';');
        const auto field = params.substr(0, pos);
        if (field.starts_with(profile_field)) {
            if (profile || field.substr(profile_field.size()) != profile_level(fps))
                return false;
            profile = true;
        } else if (field.starts_with("packetization-mode=")) {
            if (mode || field != "packetization-mode=1")
                return false;
            mode = true;
        }
        if (pos == params.npos)
            break;
        params.remove_prefix(pos + 1);
    }
    return profile && mode;
}

// Check the actual Annex B access unit before handing it to the RTP packetizer.
bool valid_unit(std::span<const uint8_t> bytes, bool idr, uint32_t fps)
{
    if (fps != 30 && fps != 60)
        return false;
    bool sps = false, pps = false, slice = false;
    for (const auto& index : webrtc::H264::FindNaluIndices(bytes)) {
        auto nal = bytes.subspan(index.payload_start_offset, index.payload_size);
        if (nal.size() < 2 || (nal.front() & 0x80))
            return false;
        const auto type = nal.front() & 31;
        if (type == 7) {
            if (nal.size() < 5 || nal[1] != 100 || nal[2] != 0 || nal[3] != (fps == 60 ? 42 : 40))
                return false;
            const auto state = webrtc::SpsParser::ParseSps(nal.subspan(1));
            if (!state || state->width != FR_WIDTH || state->height != FR_HEIGHT)
                return false;
            sps = true;
        } else if (type == 8) {
            pps = true;
        } else if (type == 1 || type == 5) {
            if ((type == 5) != idr || (idr && !(sps && pps)))
                return false;
            slice = true;
        }
    }
    return slice;
}

webrtc::scoped_refptr<webrtc::VideoFrameBuffer> wrap_texture(Stream stream, FrTexture frame)
{
    return webrtc::make_ref_counted<Texture>(std::move(stream), frame);
}

bool read_surface(const Stream& stream, const webrtc::VideoFrameBuffer& buffer, FrDecoded& out)
{
    // The private H.264 factories are the only sources of native buffers.
    if (buffer.type() != webrtc::VideoFrameBuffer::Type::kNative)
        return false;
    const auto& texture = static_cast<const Texture&>(buffer);
    if (texture.stream != stream || !texture.decoded.texture)
        return false;
    out = texture.decoded;
    return true;
}

std::unique_ptr<webrtc::VideoEncoderFactory> encoder_factory(Stream stream)
{
    return std::make_unique<Encoders>(std::move(stream));
}
std::unique_ptr<webrtc::VideoDecoderFactory> decoder_factory(Stream stream)
{
    return std::make_unique<Decoders>(std::move(stream));
}

} // namespace flux_rtc
