#include "flux_rtc.h"
#include "h264.h"

#include "api/audio/create_audio_device_module.h"
#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/create_modular_peer_connection_factory.h"
#include "api/data_channel_interface.h"
#include "api/enable_media.h"
#include "api/environment/environment_factory.h"
#include "api/make_ref_counted.h"
#include "api/stats/rtcstats_objects.h"
#include "api/video/i420_buffer.h"
#include "api/video/video_broadcaster.h"
#include "api/video_codecs/video_decoder_factory_template.h"
#include "api/video_codecs/video_decoder_factory_template_libvpx_vp8_adapter.h"
#include "api/video_codecs/video_encoder_factory_template.h"
#include "api/video_codecs/video_encoder_factory_template_libvpx_vp8_adapter.h"
#include "pc/video_track_source.h"
#include "pc/session_description.h"
#include "rtc_base/logging.h"
#include "rtc_base/network.h"
#include "rtc_base/ssl_adapter.h"
#include "rtc_base/win32_socket_init.h"
#include "libyuv/convert.h"
#include "libyuv/convert_argb.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace {
using namespace webrtc;
using Pc = PeerConnectionInterface;
constexpr int width = 1280, height = 720;
constexpr size_t input_limit = 256;

// Only compare moves competing for the same slot. The application validates
// the packet, authorization and ordering against already delivered actions.
uint32_t move_sequence(const FrInput& input)
{
    uint32_t seq;
    std::memcpy(&seq, input.bytes + 8, sizeof(seq)); // Windows x64, little endian.
    return seq;
}

// Match the app's QPC origin and conversion, including on long uptimes.
int64_t qpc_us()
{
    static const auto hz = [] {
        LARGE_INTEGER value{};
        QueryPerformanceFrequency(&value);
        return value.QuadPart;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart / hz * 1'000'000 + now.QuadPart % hz * 1'000'000 / hz;
}

uint64_t stats_us(std::optional<double> seconds)
{
    return seconds && *seconds > 0 ? static_cast<uint64_t>(std::llround(*seconds * 1e6)) : 0;
}

class Loopback final : public NetworkManager {
public:
    Loopback() : network_("loopback", "loopback", GetLoopbackIP(AF_INET), 32, ADAPTER_TYPE_LOOPBACK)
    {
        network_.AddIP(GetLoopbackIP(AF_INET));
        network_.set_default_local_address_provider(this);
    }
    void StartUpdating() override { NotifyNetworksChanged(); }
    void StopUpdating() override {}
    std::vector<const Network*> GetNetworks() const override { return {&network_}; }
    std::vector<const Network*> GetAnyAddressNetworks() override { return {}; }
    bool GetDefaultLocalAddress(int family, IPAddress* ip) const override
    {
        if (family != AF_INET)
            return false;
        *ip = GetLoopbackIP(AF_INET);
        return true;
    }

private:
    Network network_;
};

class CanvasSource : public VideoTrackSource {
public:
    CanvasSource() : VideoTrackSource(false) { SetState(kLive); }
    bool is_screencast() const override { return true; }
    VideoBroadcaster* source() override { return &frames_; }

private:
    VideoBroadcaster frames_;
};

struct Event {
    int kind;
    std::string text, mid;
    int line = 0;
};

// SDP and stats callbacks are delivered on the signaling thread. Pending
// callbacks can outlive Close(), so only retain this mailbox, never a peer.
struct Mailbox {
    std::deque<Event> events;
    FrStatus status{};
    bool local_set = false, stats_pending = false;
    flux_rtc::Stream h264;

    void fail(const char* code)
    {
        if (!status.error[0])
            std::snprintf(status.error, sizeof(status.error), "%s", code);
    }
    void emit(Event event)
    {
        if (events.size() >= 64 || event.text.size() > 65536 || event.mid.size() > 32)
            return fail("signaling_limit");
        events.push_back(std::move(event));
    }
};

struct Local : SetLocalDescriptionObserverInterface {
    explicit Local(std::shared_ptr<Mailbox> m) : box(std::move(m)) {}
    void OnSetLocalDescriptionComplete(RTCError result) override
    {
        if (result.ok())
            box->local_set = true;
        else
            box->fail("set_local_description");
    }
    std::shared_ptr<Mailbox> box;
};

struct Remote : SetRemoteDescriptionObserverInterface {
    explicit Remote(std::shared_ptr<Mailbox> m) : box(std::move(m)) {}
    void OnSetRemoteDescriptionComplete(RTCError result) override
    {
        if (result.ok())
            box->emit({FR_REMOTE_READY, {}, {}});
        else
            box->fail("set_remote_description");
    }
    std::shared_ptr<Mailbox> box;
};

bool allowed(const RTCIceCandidateStats* c)
{
    return c && c->candidate_type == "host" && c->protocol == "udp" &&
           c->address == "127.0.0.1" && c->port && *c->port > 0 && *c->port <= 65535;
}

struct Stats : RTCStatsCollectorCallback {
    Stats(std::shared_ptr<Mailbox> m, bool sending) : box(std::move(m)), host(sending) {}

    // Follow the video RTP stream to its transport and the *selected* pair.
    // Other succeeded pairs or a working DataChannel alone prove nothing.
    void check(const RTCStatsReport& report, const RTCRtpStreamStats& rtp,
               uint32_t frames, uint64_t bytes)
    {
        if (!frames || !bytes || !rtp.codec_id || !rtp.transport_id)
            return;
        const auto codec = report.GetAs<RTCCodecStats>(*rtp.codec_id);
        const auto transport = report.GetAs<RTCTransportStats>(*rtp.transport_id);
        if (!codec || codec->mime_type != (box->h264 ? "video/H264" : "video/VP8"))
            return box->fail("unexpected_video_codec");
        if (box->h264 && (!codec->sdp_fmtp_line || !flux_rtc::valid_fmtp(*codec->sdp_fmtp_line, box->h264->fps)))
            return box->fail("h264_fmtp_mismatch");
        if (!transport || !transport->selected_candidate_pair_id)
            return;
        const auto pair = report.GetAs<RTCIceCandidatePairStats>(*transport->selected_candidate_pair_id);
        if (!pair || !pair->local_candidate_id || !pair->remote_candidate_id || pair->state != "succeeded")
            return;
        const auto local = report.GetAs<RTCLocalIceCandidateStats>(*pair->local_candidate_id);
        const auto remote = report.GetAs<RTCRemoteIceCandidateStats>(*pair->remote_candidate_id);
        if (!allowed(local) || !allowed(remote))
            return box->fail("non_loopback_pair");
        auto& s = box->status;
        s.local_port = *local->port;
        s.remote_port = *remote->port;
        s.dtls = transport->dtls_state == "connected" && transport->srtp_cipher.has_value();
        s.vp8 = !box->h264;
        s.h264 = !!box->h264;
        s.frames = frames;
        s.bytes = bytes;
        s.rtt_us = stats_us(pair->current_round_trip_time);
    }

    void OnStatsDelivered(const scoped_refptr<const RTCStatsReport>& report) override
    {
        box->stats_pending = false;
        if (host) {
            for (auto stream : report->GetStatsOfType<RTCOutboundRtpStreamStats>())
                if (stream->kind == "video") {
                    check(*report, *stream, stream->frames_encoded.value_or(0), stream->bytes_sent.value_or(0));
                    box->status.implementation_verified = stream->encoder_implementation == "FluxStream NVENC";
                    box->status.retransmitted_packets = stream->retransmitted_packets_sent.value_or(0);
                    box->status.header_bytes = stream->header_bytes_sent.value_or(0);
                    box->status.retransmitted_bytes = stream->retransmitted_bytes_sent.value_or(0);
                    box->status.nack_count = stream->nack_count.value_or(0);
                    box->status.pli_count = stream->pli_count.value_or(0);
                }
        } else {
            for (auto stream : report->GetStatsOfType<RTCInboundRtpStreamStats>())
                if (stream->kind == "video") {
                    check(*report, *stream, stream->frames_decoded.value_or(0), stream->bytes_received.value_or(0));
                    const bool native = box->h264 && box->h264->backend.hardware;
                    auto& s = box->status;
                    s.implementation_verified = stream->decoder_implementation ==
                        (native ? "FluxStream D3D11VA" : "FluxStream FFmpeg");
                    s.jitter_buffer_delay_us = stats_us(stream->jitter_buffer_delay);
                    s.jitter_emitted = stream->jitter_buffer_emitted_count.value_or(0);
                    s.processing_delay_us = stats_us(stream->total_processing_delay);
                    s.frames_dropped = stream->frames_dropped.value_or(0);
                    // RFC 3550 counts duplicate packets as negative losses.
                    s.packets_lost = std::max(0, stream->packets_lost.value_or(0));
                    s.retransmitted_packets = stream->retransmitted_packets_received.value_or(0);
                    s.header_bytes = stream->header_bytes_received.value_or(0);
                    s.retransmitted_bytes = stream->retransmitted_bytes_received.value_or(0);
                    s.nack_count = stream->nack_count.value_or(0);
                    s.pli_count = stream->pli_count.value_or(0);
                }
        }
    }

    std::shared_ptr<Mailbox> box;
    bool host;
};
} // namespace

// One peer per process. Only the video producer calls push, and joins before Close.
// Only the latest decoder frame crosses from the video sink to the app.
struct FrPeer final : webrtc::PeerConnectionObserver, webrtc::DataChannelObserver,
                      webrtc::VideoSinkInterface<webrtc::VideoFrame> {
    FrPeer(bool sender, const FrH264* h264) : host(sender)
    {
        if (h264)
            box->h264 = std::make_shared<flux_rtc::H264>(*h264);
    }

    bool start()
    {
        if (box->h264) {
            const auto& codec = box->h264->backend;
            if (box->h264->fps != 30 && !(box->h264->fps == 60 && codec.hardware))
                return false;
            if (host && (!codec.release || !codec.encode || (!codec.hardware && !codec.read)))
                return false;
            if (!host && (codec.hardware ? !codec.decode_native || !codec.release_native : !codec.decode))
                return false;
        }
        LoggingConfig logs;
        logs.set_log_to_stderr(false);
        logs.set_debug_severity(LS_NONE);
        logs.set_min_severity(LS_NONE);
        InitializeLogging(std::move(logs));
        if (winsock.error() || !InitializeSSL())
            return false;
        ssl = true;
        network = Thread::CreateWithSocketServer();
        signaling = Thread::Create();
        if (!network || !signaling || !network->Start() || !signaling->Start())
            return false;
        running = true;
        return signaling->BlockingCall([this] { return open(); });
    }

    bool open()
    {
        PeerConnectionFactoryDependencies deps;
        deps.network_thread = network.get();
        deps.signaling_thread = signaling.get();
        deps.network_manager = std::make_unique<Loopback>();
        deps.env = CreateEnvironment();
        // The media engine requires audio factories. No microphone, playout
        // or audio transceiver is created in the video-only demonstration.
        deps.adm = CreateAudioDeviceModule(*deps.env, AudioDeviceModule::kDummyAudio);
        if (!deps.adm)
            return false;
        deps.audio_encoder_factory = CreateBuiltinAudioEncoderFactory();
        deps.audio_decoder_factory = CreateBuiltinAudioDecoderFactory();
        if (box->h264) {
            deps.video_encoder_factory = flux_rtc::encoder_factory(box->h264);
            deps.video_decoder_factory = flux_rtc::decoder_factory(box->h264);
        } else {
            deps.video_encoder_factory =
                std::make_unique<VideoEncoderFactoryTemplate<LibvpxVp8EncoderTemplateAdapter>>();
            deps.video_decoder_factory =
                std::make_unique<VideoDecoderFactoryTemplate<LibvpxVp8DecoderTemplateAdapter>>();
        }
        EnableMedia(deps);
        factory = CreateModularPeerConnectionFactory(std::move(deps));
        if (!factory)
            return false;
        PeerConnectionFactoryInterface::Options options;
        options.network_ignore_mask = 0;
        options.disable_network_monitor = true;
        factory->SetOptions(options);
        Pc::RTCConfiguration config;
        config.bundle_policy = Pc::kBundlePolicyMaxBundle;
        config.tcp_candidate_policy = Pc::kTcpCandidatePolicyDisabled;
        config.set_port_allocator_flags(PORTALLOCATOR_DISABLE_STUN | PORTALLOCATOR_DISABLE_RELAY |
                                        PORTALLOCATOR_DISABLE_TCP);
        auto result = factory->CreatePeerConnectionOrError(config, PeerConnectionDependencies(this));
        if (!result.ok())
            return false;
        pc = result.MoveValue();
        if (!host)
            return true;
        source = make_ref_counted<CanvasSource>();
        auto track = factory->CreateVideoTrack(source, "canvas");
        if (!track)
            return false;
        auto added = pc->AddTrack(track, {"flux"});
        if (!added.ok())
            return false;
        sender = added.MoveValue();
        if (box->h264 && !set_budget(FR_MAX_BPS))
            return false;
        BitrateSettings budget;
        budget.start_bitrate_bps = box->h264 ? FR_MAX_BPS : 4'000'000;
        budget.max_bitrate_bps = box->h264 ? FR_MAX_BPS : 6'000'000;
        if (!pc->SetBitrate(budget).ok())
            return false;
        auto channel = pc->CreateDataChannelOrError("control", nullptr);
        if (!channel.ok())
            return false;
        data = channel.MoveValue();
        data->RegisterObserver(this);
        if (box->h264 && box->h264->backend.hardware) {
            DataChannelInit init;
            init.ordered = false;
            init.maxRetransmits = 0;
            auto moves = pc->CreateDataChannelOrError("motion", &init);
            if (!moves.ok())
                return false;
            motion = moves.MoveValue();
            motion->RegisterObserver(&motion_observer);
        }
        pc->SetLocalDescription(make_ref_counted<Local>(box));
        return true;
    }

    ~FrPeer() override
    {
        if (running) {
            signaling->BlockingCall([this] {
                if (data)
                    data->UnregisterObserver();
                if (motion)
                    motion->UnregisterObserver();
                if (track)
                    track->RemoveSink(this);
                if (pc)
                    pc->Close();
                data = nullptr;
                motion = nullptr;
                track = nullptr;
                sender = nullptr;
                source = nullptr;
                pc = nullptr;
                factory = nullptr;
            });
            signaling->Stop();
            network->Stop();
        }
        if (ssl)
            CleanupSSL();
    }

    bool set_budget(uint32_t bps)
    {
        if (!sender || !box->h264 || bps > FR_MAX_BPS)
            return false;
        // A zero application budget pauses the codec without destroying the
        // RTP stream. WebRTC may suppress SetRates entirely during suspension.
        if (bps) {
            auto parameters = sender->GetParameters();
            if (parameters.encodings.size() != 1)
                return false;
            parameters.degradation_preference = DegradationPreference::MAINTAIN_FRAMERATE_AND_RESOLUTION;
            parameters.encodings[0].max_bitrate_bps = bps;
            parameters.encodings[0].max_framerate = box->h264->fps;
            if (!sender->SetParameters(parameters).ok())
                return false;
        }
        auto& paused = box->status.paused;
        if (bool(paused) != !bps) {
            if (!data || !box->status.control || !data->Send(DataBuffer(bps ? "play" : "hold")))
                return false;
            paused = !bps;
            if (bps)
                box->h264->resume = true;
        }
        box->h264->budget = bps;
        return true;
    }

    void OnSignalingChange(Pc::SignalingState) override {}
    void OnIceGatheringChange(Pc::IceGatheringState state) override
    {
        if (state == Pc::kIceGatheringComplete && !gathered)
            box->fail("loopback_gathering_empty");
    }
    void OnConnectionChange(Pc::PeerConnectionState state) override
    {
        using State = Pc::PeerConnectionState;
        auto& value = box->status.connection;
        switch (state) {
        case State::kConnected: value = FR_CONNECTED; break;
        case State::kDisconnected:
        case State::kClosed: value = FR_DISCONNECTED; break;
        case State::kFailed: value = FR_FAILED; break;
        default: value = FR_CONNECTING;
        }
    }
    void OnIceCandidate(const IceCandidate* c) override
    {
        gathered = true;
        box->emit({FR_ICE, c->ToString(), c->sdp_mid(), c->sdp_mline_index()});
    }
    void OnTrack(scoped_refptr<RtpTransceiverInterface> transceiver) override
    {
        auto media = transceiver->receiver()->track();
        if (host || track || !media || media->kind() != MediaStreamTrackInterface::kVideoKind)
            return box->fail("unexpected_track");
        if (box->h264 && box->h264->backend.hardware)
            transceiver->receiver()->SetJitterBufferMinimumDelay(0.0);
        track = static_cast<VideoTrackInterface*>(media.get());
        track->AddOrUpdateSink(this, VideoSinkWants{});
    }
    void OnFrame(const VideoFrame& frame) override
    {
        const auto& stream = box->h264;
        const bool native = stream && stream->backend.hardware;
        const auto sink = native ? qpc_us() : 0;
        {
            std::lock_guard lock(video_lock);
            latest = frame.video_frame_buffer();
            latest_sink_us = sink;
            ++received;
        }
        if (native && stream->backend.notify_frame)
            stream->backend.notify_frame(stream->backend.context);
    }

    struct MotionObserver final : DataChannelObserver {
        explicit MotionObserver(FrPeer& owner) : owner(owner) {}
        void OnStateChange() override {}
        void OnMessage(const DataBuffer& buffer) override { owner.receive_input(buffer, true); }
        FrPeer& owner;
    };

    void OnDataChannel(scoped_refptr<DataChannelInterface> channel) override
    {
        if (host || channel->negotiated() || !channel->protocol().empty() || channel->maxPacketLifeTime())
            return box->fail("unexpected_channel");
        if (channel->label() == "control" && !data && channel->ordered() && !channel->maxRetransmitsOpt()) {
            data = std::move(channel);
            data->RegisterObserver(this);
        } else if (channel->label() == "motion" && !motion && box->h264 && box->h264->backend.hardware &&
                   !channel->ordered() && channel->maxRetransmitsOpt() == 0) {
            motion = std::move(channel);
            motion->RegisterObserver(&motion_observer);
        } else {
            return box->fail("unexpected_channel");
        }
    }
    void OnStateChange() override {}
    void OnMessage(const DataBuffer& buffer) override
    {
        // Do not re-enter WebRTC from DataChannel callbacks.
        if (buffer.binary)
            return receive_input(buffer, false);
        if (box->h264 && !host && received_control && buffer.data.size() == 4) {
            auto& paused = box->status.paused;
            if (std::memcmp(buffer.data.data(), paused ? "play" : "hold", 4))
                return box->fail("unexpected_playback_state");
            paused = !paused;
            return;
        }
        if (buffer.data.size() != 4 ||
            std::memcmp(buffer.data.data(), host ? "ping" : "pong", 4) || received_control ||
            (!host && !sent_control))
            return box->fail("unexpected_control");
        received_control = true;
    }

    // These queues and both channel observers live on the signaling thread.
    void receive_input(const DataBuffer& buffer, bool move)
    {
        FrInput packet{};
        if (!box->h264 || !box->h264->backend.hardware || !sent_control || !received_control ||
            !buffer.binary || buffer.size() != sizeof(packet.bytes) || (move && !host))
            return box->fail("unexpected_input");
        std::memcpy(packet.bytes, buffer.data.data(), sizeof(packet.bytes));
        packet.motion = move;
        if (move) {
            if (!incoming_move || move_sequence(packet) > move_sequence(*incoming_move))
                incoming_move = packet;
        } else if (inputs.size() < input_limit) {
            inputs.push_back(packet);
        } else {
            box->fail("input_overflow");
        }
    }

    bool input_ready() const
    {
        const auto& s = box->status;
        return s.connection == FR_CONNECTED && s.control && s.motion && !s.error[0];
    }
    bool send_input(const FrInput& packet)
    {
        if (!input_ready())
            return false;
        if (packet.motion) {
            if (host || packet.motion != 1)
                return false;
            outgoing_move = packet;
            return true;
        }
        if (data->buffered_amount() >= input_limit * sizeof(packet.bytes) ||
            !data->Send(DataBuffer(CopyOnWriteBuffer(packet.bytes), true))) {
            box->fail("input_send");
            return false;
        }
        return true;
    }
    bool pull_input(FrInput& packet)
    {
        if (!input_ready())
            return false;
        if (!inputs.empty()) {
            packet = inputs.front();
            inputs.pop_front();
        } else if (incoming_move) {
            packet = *incoming_move;
            incoming_move.reset();
        } else {
            return false;
        }
        return true;
    }

    void control()
    {
        auto& s = box->status;
        const auto state = data ? data->state() : DataChannelInterface::kConnecting;
        const auto moves = motion ? motion->state() : DataChannelInterface::kConnecting;
        s.channel = state == DataChannelInterface::kOpen;
        s.motion = moves == DataChannelInterface::kOpen;
        if (state >= DataChannelInterface::kClosing || moves >= DataChannelInterface::kClosing) {
            s.connection = FR_DISCONNECTED;
            s.control = 0;
            return;
        }
        if (!s.channel)
            return;
        if (!sent_control && (!host || received_control)) {
            sent_control = data->Send(DataBuffer(host ? "pong" : "ping"));
            if (!sent_control)
                return box->fail("control_send");
        }
        s.messages_sent = data->messages_sent();
        s.messages_received = data->messages_received();
        s.control = sent_control && received_control && s.messages_sent >= 1 && s.messages_received >= 1;
        if (outgoing_move && input_ready() && !motion->buffered_amount()) {
            if (!motion->Send(DataBuffer(CopyOnWriteBuffer(outgoing_move->bytes), true)))
                return box->fail("motion_send");
            outgoing_move.reset();
        }
    }

    void input(const FrSignal& event)
    {
        if (event.kind == FR_ICE) {
            auto candidate = IceCandidate::Create(event.mid, event.line, event.text);
            if (!candidate || !pc->AddIceCandidate(candidate.get()))
                box->fail("add_candidate");
            return;
        }
        if (event.kind != (host ? FR_ANSWER : FR_OFFER))
            return box->fail("description_type");
        auto description = CreateSessionDescription(host ? SdpType::kAnswer : SdpType::kOffer, event.text);
        if (!description)
            return box->fail("parse_description");
        // Validate the peer's parsed video format before allowing negotiation.
        // The selected RTP codec and the encoded SPS are checked separately.
        bool compatible = false;
        for (const auto& content : description->description()->contents()) {
            const auto* video = content.media_description()->as_video();
            if (!video || content.rejected)
                continue;
            for (const auto& codec : video->codecs()) {
                if (box->h264 ? flux_rtc::supported_h264(SdpVideoFormat(codec.name, codec.params), box->h264->fps)
                              : codec.name == "VP8")
                    compatible = true;
            }
        }
        if (!compatible)
            return box->fail("video_format_mismatch");
        pc->SetRemoteDescription(std::move(description), make_ref_counted<Remote>(box));
    }

    void poll(FrSignal& out, FrStatus& status, bool stats)
    {
        control();
        if (stats && !box->stats_pending && box->status.connection == FR_CONNECTED) {
            box->stats_pending = true;
            pc->GetStats(make_ref_counted<Stats>(box, host).get());
        }
        if (box->local_set) {
            box->local_set = false;
            box->emit({host ? FR_OFFER : FR_ANSWER, pc->local_description()->ToString(), {}});
        }
        out.kind = FR_NONE;
        if (!box->events.empty()) {
            auto event = std::move(box->events.front());
            box->events.pop_front();
            out.kind = event.kind;
            out.line = event.line;
            std::memcpy(out.text, event.text.c_str(), event.text.size() + 1);
            std::memcpy(out.mid, event.mid.c_str(), event.mid.size() + 1);
            if (!host && out.kind == FR_REMOTE_READY)
                pc->SetLocalDescription(make_ref_counted<Local>(box));
        }
        status = box->status;
        if (const auto& codec = box->h264) {
            if (const auto error = codec->failure.load())
                std::snprintf(status.error, sizeof(status.error), "%s", error);
            status.to_i420 = codec->reads;
            status.scaled = codec->scaled;
            status.codec_frames = codec->frames;
            status.idrs = codec->idrs;
            status.rate_calls = codec->rates;
            status.applied_bps = codec->applied;
        }
    }

    int push(const uint8_t* bgra, int64_t timestamp)
    {
        if (!source || box->h264)
            return 0;
        auto yuv = I420Buffer::Create(width, height);
        if (libyuv::ARGBToI420(bgra, 4 * width, yuv->MutableDataY(), yuv->StrideY(),
                               yuv->MutableDataU(), yuv->StrideU(), yuv->MutableDataV(),
                               yuv->StrideV(), width, height))
            return 0;
        source->source()->OnFrame(VideoFrame::Builder().set_video_frame_buffer(yuv)
                                      .set_timestamp_us(timestamp).build());
        return 1;
    }

    int pull(uint8_t* bgra, uint32_t* count)
    {
        if (box->h264 && box->h264->backend.hardware)
            return -1;
        scoped_refptr<VideoFrameBuffer> frame;
        {
            std::lock_guard lock(video_lock);
            frame = std::move(latest);
            *count = received;
        }
        if (!frame)
            return 0;
        const int w = box->h264 ? FR_WIDTH : width, h = box->h264 ? FR_HEIGHT : height;
        if (frame->width() != w || frame->height() != h)
            return -1;
        auto yuv = frame->ToI420();
        const auto convert = box->h264 ? libyuv::H420ToARGB : libyuv::I420ToARGB;
        if (!yuv || convert(yuv->DataY(), yuv->StrideY(), yuv->DataU(), yuv->StrideU(),
                            yuv->DataV(), yuv->StrideV(), bgra, 4 * w, w, h))
            return -1;
        return 1;
    }

    int pull_native(FrDecoded& out, uint32_t& count)
    {
        if (host || !box->h264 || !box->h264->backend.hardware)
            return -1;
        // The caller may use the prior texture until this point. Release
        // before taking the lock to keep the decoder pool available.
        leased = nullptr;
        int64_t sink;
        {
            std::lock_guard lock(video_lock);
            leased = std::move(latest);
            sink = latest_sink_us;
            count = received;
        }
        if (!leased)
            return 0;
        if (!flux_rtc::read_surface(box->h264, *leased, out))
            return -1;
        out.sink_us = sink;
        return 1;
    }

    const bool host;
    WinsockInitializer winsock;
    bool gathered = false;
    bool running = false, ssl = false, sent_control = false, received_control = false;
    std::unique_ptr<Thread> network, signaling;
    std::shared_ptr<Mailbox> box = std::make_shared<Mailbox>();
    scoped_refptr<PeerConnectionFactoryInterface> factory;
    scoped_refptr<Pc> pc;
    MotionObserver motion_observer{*this};
    scoped_refptr<DataChannelInterface> data, motion;
    std::deque<FrInput> inputs;
    std::optional<FrInput> incoming_move, outgoing_move;
    scoped_refptr<CanvasSource> source;
    scoped_refptr<RtpSenderInterface> sender;
    scoped_refptr<VideoTrackInterface> track;
    std::mutex video_lock;
    scoped_refptr<VideoFrameBuffer> latest, leased;
    int64_t latest_sink_us = 0;
    uint32_t received = 0;
};

extern "C" __declspec(dllexport) const FrApi* flux_rtc_v5()
{
    static const FrApi api{
        [](int host, const FrH264* media) -> FrPeer* {
            auto peer = std::make_unique<FrPeer>(host != 0, media);
            return peer->start() ? peer.release() : nullptr;
        },
        [](FrPeer* peer) { delete peer; },
        [](FrPeer* peer, const FrSignal* in) {
            peer->signaling->BlockingCall([&] { peer->input(*in); });
        },
        [](FrPeer* peer, FrSignal* out, FrStatus* status, int stats) {
            peer->signaling->BlockingCall([&] { peer->poll(*out, *status, stats != 0); });
        },
        [](FrPeer* peer, const uint8_t* pixels, int64_t timestamp) { return peer->push(pixels, timestamp); },
        [](FrPeer* peer, const FrTexture* texture) {
            auto frame = flux_rtc::wrap_texture(peer->box->h264, *texture);
            peer->source->source()->OnFrame(VideoFrame::Builder().set_video_frame_buffer(std::move(frame))
                                             .set_timestamp_us(texture->source_us).build());
        },
        [](FrPeer* peer, uint32_t bps) -> int {
            return peer->signaling->BlockingCall([&] { return peer->set_budget(bps); });
        },
        [](FrPeer* peer) -> int {
            return peer->signaling->BlockingCall([&] {
                return peer->sender && peer->sender->GenerateKeyFrame({}).ok();
            });
        },
        [](FrPeer* peer, uint8_t* pixels, uint32_t* count) { return peer->pull(pixels, count); },
        [](FrPeer* peer, FrDecoded* frame, uint32_t* count) { return peer->pull_native(*frame, *count); },
        [](FrPeer* peer, const FrInput* packet) -> int {
            return peer->signaling->BlockingCall([&] { return peer->send_input(*packet); });
        },
        [](FrPeer* peer, FrInput* packet) -> int {
            return peer->signaling->BlockingCall([&] { return peer->pull_input(*packet); });
        }
    };
    return &api;
}
