#include "../rtc_bridge/h264.h"

#include "api/environment/environment_factory.h"
#include "modules/video_coding/include/video_codec_interface.h"
#include "modules/video_coding/include/video_error_codes.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <vector>

namespace {
using namespace webrtc;
using enum VideoFrameType;

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d failed: %s\n", __LINE__, #expr); std::exit(1); } } while (false)

// SPS, PPS and the start of an IDR slice from the 1080p30 NV12 NVENC probe.
// The bridge checks Annex B headers. No slice decoder is needed here.
constexpr auto idr = std::to_array<uint8_t>({
    0, 0, 0, 1, 0x67, 0x64, 0, 0x28, 0xac, 0x2b, 0x20, 0x0f, 0, 0x44, 0xfc, 0xb8,
    0x0b, 0x50, 0x10, 0x10, 0x14, 0, 0, 0x0f, 0xa0, 0, 3, 0xa9, 0x82, 0x10,
    0, 0, 0, 1, 0x68, 0xeb, 0x8f, 0x2c, 0, 0, 0, 1, 0x65, 0xb8, 4, 0xff
});
constexpr uint8_t delta[] = {0, 0, 1, 0x41, 0x9a};
const SdpVideoFormat format("H264", {{"profile-level-id", "640028"}, {"packetization-mode", "1"}});
const SdpVideoFormat format60("H264", {{"profile-level-id", "64002a"}, {"packetization-mode", "1"}});
// Only change the level_idc field of the header fixture for the 60 fps checks.
constexpr auto idr42 = [] {
    auto sample = idr;
    sample[7] = 42;
    return sample;
}();

struct Backend {
    uint32_t held = 0, releases = 0, submissions = 0;
    FrEncode last{};
    bool ignore_key = false;

    // Simulate one reusable texture slot with the frame number as its contents.
    scoped_refptr<VideoFrameBuffer> capture(uint32_t number)
    {
        if (held)
            return nullptr;
        held = number;
        return flux_rtc::wrap_texture(stream, {&held, 7, number, number * 33'333LL});
    }

    static void release(void* context, uint32_t slot)
    {
        auto& self = *static_cast<Backend*>(context);
        CHECK(slot == 7 && self.held);
        self.held = 0;
        ++self.releases;
    }

    static int read(void* context, const FrTexture* texture, FrPlanes* out)
    {
        auto& self = *static_cast<Backend*>(context);
        CHECK(texture->texture == &self.held && texture->frame == self.held);
        out->y[out->stride_y] = static_cast<uint8_t>(self.held);
        out->u[out->stride_u] = 80;
        out->v[out->stride_v] = 160;
        return 1;
    }

    static int encode(void* context, const FrTexture* texture, const FrEncode* input, FrUnit* out)
    {
        auto& self = *static_cast<Backend*>(context);
        CHECK(texture->texture == &self.held && texture->slot == 7 && texture->frame == self.held);
        CHECK(texture->source_us == self.held * 33'333LL);
        ++self.submissions;
        self.last = *input;
        const auto& key = self.stream->fps == 60 ? idr42 : idr;
        *out = input->force_idr && !self.ignore_key ? FrUnit{key.data(), static_cast<uint32_t>(key.size()), 1, 23}
                                                    : FrUnit{delta, sizeof(delta), 0, 26};
        return 1;
    }

    explicit Backend(uint32_t fps = 0)
        : stream(std::make_shared<flux_rtc::H264>(FrH264{this, release, read, encode, nullptr, fps, fps == 60}))
    {}
    flux_rtc::Stream stream;
};

struct Receiver final : DecodedImageCallback {
    scoped_refptr<VideoFrameBuffer> surface;
    unsigned leases = 0, releases = 0;
    bool fail = false;
    bool busy = false;

    int32_t Decoded(VideoFrame& frame) override
    {
        CHECK(frame.rtp_timestamp() == 0xfffffffeu && !surface);
        surface = frame.video_frame_buffer();
        return WEBRTC_VIDEO_CODEC_OK;
    }

    static int decode(void* ctx, const uint8_t*, uint32_t size, uint32_t rtp, int key, FrDecoded* out)
    {
        auto& self = *static_cast<Receiver*>(ctx);
        CHECK(key && size == idr.size() && rtp == 0xfffffffeu);
        if (self.busy)
            return FR_DECODE_NO_OUTPUT;
        CHECK(!self.leases);
        if (self.fail)
            return 0;
        ++self.leases;
        *out = {ctx, 2, 0, 1234, 1300, 1360, 0, 1, 8};
        return 1;
    }

    static void release(void* ctx, uint32_t slot)
    {
        auto& self = *static_cast<Receiver*>(ctx);
        CHECK(slot == 2 && self.leases == 1);
        --self.leases;
        ++self.releases;
    }
};

void hardware_receiver(uint32_t fps)
{
    Receiver receiver;
    const auto stream = std::make_shared<flux_rtc::H264>(
        FrH264{&receiver, nullptr, nullptr, nullptr, nullptr, fps, 1, Receiver::decode, Receiver::release});
    const auto factory = flux_rtc::decoder_factory(stream);
    const auto& expected = fps == 60 ? format60 : format;
    const auto& sample = fps == 60 ? idr42 : idr;
    const auto& wrong = fps == 60 ? idr : idr42;
    CHECK(factory->GetSupportedFormats() == std::vector{expected});
    const auto env = CreateEnvironment();
    CHECK(!factory->Create(env, fps == 60 ? format : format60));
    const auto decoder = factory->Create(env, expected);
    CHECK(decoder && decoder->GetDecoderInfo().is_hardware_accelerated);
    CHECK(decoder->GetDecoderInfo().implementation_name == "FluxStream D3D11VA");
    VideoDecoder::Settings settings;
    settings.set_codec_type(kVideoCodecH264);
    CHECK(decoder->Configure(settings));
    CHECK(decoder->RegisterDecodeCompleteCallback(&receiver) == WEBRTC_VIDEO_CODEC_OK);
    EncodedImage image;
    image.SetRtpTimestamp(0xfffffffeu);
    image.SetFrameType(kVideoFrameKey);
    image.SetEncodedData(EncodedImageBuffer::Create(sample.data(), sample.size()));
    CHECK(decoder->Decode(image, 0) == WEBRTC_VIDEO_CODEC_OK);
    CHECK(receiver.surface && receiver.leases == 1 && stream->frames == 1 && stream->idrs == 1);
    CHECK(receiver.surface->type() == VideoFrameBuffer::Type::kNative && stream->reads == 0);
    FrDecoded out{};
    auto held = std::move(receiver.surface);
    CHECK(flux_rtc::read_surface(stream, *held, out));
    CHECK(out.texture == &receiver && out.slot == 2 && out.rtp == 0xfffffffeu);
    CHECK(out.received_us == 1234 && out.decoded_us == 1300 && out.converted_us == 1360);
    CHECK(out.slice == 1 && out.array_size == 8);
    const auto failure = [&] {
        const auto* text = stream->failure.load();
        return std::string_view(text ? text : "");
    };
    // An occupied presentation pool must neither invalidate an outstanding
    // lease nor turn a successfully consumed picture into a decoder failure.
    receiver.busy = true;
    CHECK(decoder->Decode(image, 0) == WEBRTC_VIDEO_CODEC_NO_OUTPUT);
    CHECK(failure().empty() && !receiver.surface && receiver.leases == 1 && !receiver.releases);
    CHECK(stream->frames == 2 && stream->idrs == 2);
    receiver.busy = false;
    CHECK(!held->ToI420() && stream->reads == 1 && failure() == "unexpected_i420");
    CHECK(!held->Scale(640, 360) && stream->scaled == 1 && failure() == "unexpected_scale");
    held = nullptr;
    CHECK(!receiver.leases && receiver.releases == 1);
    CHECK(decoder->Decode(image, 0) == WEBRTC_VIDEO_CODEC_OK && receiver.surface);
    receiver.surface = nullptr;
    CHECK(receiver.releases == 2 && !receiver.leases);
    receiver.fail = true;
    CHECK(decoder->Decode(image, 0) == WEBRTC_VIDEO_CODEC_ERROR);
    CHECK(failure() == "d3d11va_decode_failed");
    image.SetEncodedData(EncodedImageBuffer::Create(wrong.data(), wrong.size()));
    CHECK(decoder->Decode(image, 0) == WEBRTC_VIDEO_CODEC_ERROR);
    CHECK(failure() == "h264_invalid_input" && !receiver.surface);
    CHECK(receiver.releases == 2 && stream->frames == 3);
    CHECK(decoder->Release() == WEBRTC_VIDEO_CODEC_OK);
}

void native_frame()
{
    Backend backend;
    auto buffer = backend.capture(42);
    CHECK(buffer->type() == VideoFrameBuffer::Type::kNative);
    CHECK(buffer->width() == 1920 && buffer->height() == 1080);
    {
        auto frame = VideoFrame::Builder().set_video_frame_buffer(buffer).build();
        buffer = nullptr;
        CHECK(backend.releases == 0 && !backend.capture(43));
        CHECK(backend.stream->reads == 0);
        const auto yuv = frame.video_frame_buffer()->ToI420();
        CHECK(yuv && yuv->DataY()[yuv->StrideY()] == 42);
        CHECK(yuv->DataU()[yuv->StrideU()] == 80 && yuv->DataV()[yuv->StrideV()] == 160);
        CHECK(backend.stream->reads == 1 && backend.stream->scaled == 0);
        CHECK(!backend.capture(43));
    }
    CHECK(backend.releases == 1);
    buffer = backend.capture(43);
    CHECK(buffer && backend.held == 43);
    buffer = nullptr;
    CHECK(backend.releases == 2);
    hardware_receiver(30);
    hardware_receiver(60);
}

void h264()
{
    using flux_rtc::valid_fmtp;
    using flux_rtc::valid_unit;
    CHECK(valid_fmtp("packetization-mode=1;profile-level-id=640028"));
    CHECK(valid_fmtp("profile-level-id=640028; packetization-mode=1"));
    CHECK(valid_fmtp("profile-level-id=64002a;packetization-mode=1", 60));
    CHECK(!valid_fmtp("profile-level-id=64002a;packetization-mode=1", 30));
    CHECK(!valid_fmtp("profile-level-id=640028;packetization-mode=1", 60));
    CHECK(!valid_fmtp("profile-level-id=640028;packetization-mode=1", 45));
    CHECK(!valid_fmtp("profile-level-id=640028"));
    CHECK(!valid_fmtp("packetization-mode=0;profile-level-id=640028"));
    CHECK(!valid_fmtp("packetization-mode=1;profile-level-id=64001f"));
    CHECK(!valid_fmtp("packetization-mode=1;profile-level-id=640028;profile-level-id=420028"));
    CHECK(valid_unit(idr, true) && valid_unit(delta, false));
    CHECK(!valid_unit(idr, false) && !valid_unit(delta, true));
    CHECK(!valid_unit(std::span(idr).subspan(38), true)); // IDR without SPS/PPS
    CHECK(!valid_unit(std::span(idr).first(38), true));   // no slice
    auto bad = idr;
    bad[5] = 0x42;
    CHECK(!valid_unit(bad, true));
    bad = idr;
    bad[7] = 0x1f;
    CHECK(!valid_unit(bad, true));
    bad = idr;
    bad[11] = 0x0a; // 80 macroblocks wide instead of 120
    CHECK(!valid_unit(bad, true));
    bad = idr;
    bad[13] = 0x43; // 67 macroblocks high instead of 68
    CHECK(!valid_unit(bad, true));
    bad = idr;
    bad[34] = 0x09; // AUD in place of PPS
    CHECK(!valid_unit(bad, true));

    Backend backend;
    const auto env = CreateEnvironment();
    const auto encoders = flux_rtc::encoder_factory(backend.stream);
    const auto decoders = flux_rtc::decoder_factory(backend.stream);
    CHECK(encoders->GetSupportedFormats() == std::vector{format});
    CHECK(decoders->GetSupportedFormats() == std::vector{format});
    const auto encoder = encoders->Create(env, format);
    const auto decoder = decoders->Create(env, format);
    CHECK(encoder && decoder);
    const auto info = encoder->GetEncoderInfo();
    CHECK(info.supports_native_handle && info.is_hardware_accelerated && !info.scaling_settings.thresholds);
    CHECK(!decoder->GetDecoderInfo().is_hardware_accelerated);
    auto mismatch = format;
    mismatch.parameters["profile-level-id"] = "64001f";
    CHECK(!encoders->Create(env, mismatch) && !decoders->Create(env, mismatch));
    mismatch = format;
    mismatch.parameters["packetization-mode"] = "0";
    CHECK(!encoders->Create(env, mismatch) && !decoders->Create(env, mismatch));
    VideoCodec codec;
    codec.codecType = kVideoCodecH264;
    codec.width = 1280;
    codec.height = 720;
    codec.maxFramerate = 30;
    CHECK(encoder->InitEncode(&codec, {1, 1200}) == WEBRTC_VIDEO_CODEC_ERROR);
}

struct Sender final : EncodedImageCallback {
    Backend backend;
    std::unique_ptr<VideoEncoder> encoder;
    uint32_t delivered = 0, dropped = 0, number = 0, rtp = 0;
    bool key = false, requestDrop = false;

    explicit Sender(uint32_t fps = 30) : backend(fps)
    {
        encoder = flux_rtc::encoder_factory(backend.stream)->Create(CreateEnvironment(), fps == 60 ? format60 : format);
        VideoCodec codec;
        codec.codecType = kVideoCodecH264;
        codec.width = FR_WIDTH;
        codec.height = FR_HEIGHT;
        codec.maxFramerate = fps;
        codec.startBitrate = 8000;
        CHECK(encoder && encoder->InitEncode(&codec, {1, 1200}) == WEBRTC_VIDEO_CODEC_OK);
        CHECK(encoder->RegisterEncodeCompleteCallback(this) == WEBRTC_VIDEO_CODEC_OK);
    }

    Result OnEncodedImage(const EncodedImage& image, const CodecSpecificInfo* info) override
    {
        CHECK(info && info->codecType == kVideoCodecH264);
        const auto& h264 = info->codecSpecific.H264;
        CHECK(h264.packetization_mode == H264PacketizationMode::NonInterleaved);
        CHECK(image.RtpTimestamp() == rtp && backend.last.rtp == rtp);
        CHECK(image.capture_time_ms_ == number * 33 && image.NtpTimeMs() == 5000 + number * 33);
        CHECK(image._encodedWidth == FR_WIDTH && image._encodedHeight == FR_HEIGHT);
        key = image.IsKey();
        CHECK(key == h264.idr_frame && image.qp_ == (key ? 23 : 26));
        if (backend.stream->backend.hardware)
            CHECK(image.PlayoutDelay() == VideoPlayoutDelay::Minimal());
        const auto& header = backend.stream->fps == 60 ? idr42 : idr;
        const std::span<const uint8_t> expected = key ? std::span<const uint8_t>(header) : delta;
        CHECK(image.data() != expected.data() && std::ranges::equal(image, expected));
        ++delivered;
        Result result(Result::OK);
        result.drop_next_frame = requestDrop;
        return result;
    }

    void OnFrameDropped(uint32_t timestamp, int spatial, bool end) override
    {
        CHECK(timestamp == rtp && spatial == 0 && end);
        ++dropped;
    }

    void rates(uint32_t bps)
    {
        VideoBitrateAllocation allocation;
        CHECK(allocation.SetBitrate(0, 0, bps));
        encoder->SetRates({allocation, 30});
    }

    void send(VideoFrameType type = kVideoFrameDelta, int expected = WEBRTC_VIDEO_CODEC_OK)
    {
        ++number;
        rtp = 0xfffffff0u + (number - 1) * 3000; // cross the RTP wrap on the second frame
        const auto buffer = backend.capture(number);
        CHECK(buffer);
        auto frame = VideoFrame::Builder().set_video_frame_buffer(buffer).set_rtp_timestamp(rtp)
                         .set_timestamp_ms(number * 33).set_ntp_time_ms(5000 + number * 33).build();
        const std::vector types{type};
        CHECK(encoder->Encode(frame, &types) == expected);
        CHECK(backend.stream->reads == 0 && backend.stream->scaled == 0);
        if (expected == WEBRTC_VIDEO_CODEC_OK)
            CHECK(delivered + dropped == number && backend.stream->frames == delivered);
    }
};

void rate_change()
{
    Sender s;
    const auto& last = s.backend.last;
    auto& stream = *s.backend.stream;
    s.send();
    CHECK(last.target_bps == 8'000'000);
    s.rates(6'000'000);
    s.rates(2'000'000);
    CHECK(stream.rates == 2 && stream.applied == 8'000'000 && s.backend.submissions == 1);
    s.send();
    CHECK(last.allocation_bps == 2'000'000 && last.target_bps == 2'000'000 && !s.key);
    stream.budget = 4'000'000;
    s.rates(8'000'000);
    s.send();
    CHECK(last.budget_bps == 4'000'000 && last.allocation_bps == 8'000'000 && last.target_bps == 4'000'000);
    s.rates(0);
    s.send();
    CHECK(s.dropped == 1 && s.delivered == 3 && s.backend.submissions == 3);
    s.rates(4'000'000);
    s.send();
    CHECK(s.key && !last.request_key && last.force_idr && stream.applied == 4'000'000);
    s.send();
    CHECK(!s.key);
    s.rates(0);
    s.rates(2'000'000);
    s.send();
    CHECK(s.key && stream.applied == 2'000'000 && stream.frames == 6 && stream.idrs == 3);
    VideoEncoder::RateControlParameters disabled;
    CHECK(disabled.target_bitrate.SetBitrate(0, 0, 0));
    CHECK(disabled.bitrate.SetBitrate(0, 0, 500'000));
    s.encoder->SetRates(disabled); // The unadjusted target still disables this layer.
    s.send();
    CHECK(s.dropped == 2 && s.delivered == 6);
    s.rates(4'000'000);
    s.send();
    CHECK(s.key && last.force_idr && stream.frames == 7);
}

void keyframe()
{
    Sender fast(60);
    fast.send();
    fast.send();
    CHECK(fast.delivered == 2 && !fast.key);
    Sender s;
    const auto& last = s.backend.last;
    s.send();
    CHECK(s.key && !last.request_key && last.force_idr);
    s.send();
    CHECK(!s.key && !last.force_idr);
    s.send(kEmptyFrame);
    CHECK(s.dropped == 1 && s.backend.submissions == 2);
    s.send(kVideoFrameKey);
    CHECK(s.key && last.request_key && last.force_idr);
    s.send();
    CHECK(!s.key && s.delivered == 4 && s.backend.stream->idrs == 2);
    s.requestDrop = true;
    s.send();
    s.requestDrop = false;
    s.send(kVideoFrameKey); // Honor drop_next_frame and defer the key request.
    CHECK(s.dropped == 2 && s.delivered == 5 && s.backend.submissions == 5);
    s.send();
    CHECK(s.key && last.force_idr && s.delivered == 6);
    s.backend.ignore_key = true;
    s.send(kVideoFrameKey, WEBRTC_VIDEO_CODEC_ERROR);
    const auto* failure = s.backend.stream->failure.load();
    CHECK(s.delivered == 6 && failure && std::string_view(failure) == "h264_invalid_output");
    CHECK(s.encoder->Release() == WEBRTC_VIDEO_CODEC_OK);
    s.send(kVideoFrameDelta, WEBRTC_VIDEO_CODEC_UNINITIALIZED);
}
} // namespace

int main(int argc, char** argv)
{
    const std::string_view test = argc == 2 ? argv[1] : "";
    if (test == "native_frame") native_frame();
    else if (test == "h264") h264();
    else if (test == "rate_change") rate_change();
    else if (test == "keyframe") keyframe();
    else return 2;
    return 0;
}
