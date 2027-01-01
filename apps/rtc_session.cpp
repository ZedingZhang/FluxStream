#include "rtc_session.h"
#include "rtc_panel.h"
#include "rtc_h264.h"
#include "rtc_input.h"
#include "rtc_trace.h"
#include "session/startup.h"
#include "session/termination.h"
#include "session/render_recovery.h"
#include "video/display.h"
#include "session/video_progress.h"
#include "video/color.h"
#include "flux_rtc.h"
#include "capture/device.h"
#include "capture/frame_id.h"
#include "host/canvas.h"
#include "session/signaling.h"
#include "session/wakeup.h"

#include <bit>
#include <chrono>
#include <cstdio>
#include <exception>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <string_view>
#include <utility>

namespace flux {
namespace {
namespace fs = std::filesystem;
constexpr unsigned width = 1280, height = 720, stride = width * 4;

struct BridgeFailure { const char* reason; };

// Only the lab opts a specific child process into an injected failure.
const char* startup_test(bool host)
{
    wchar_t value[32]{};
    const auto length = GetEnvironmentVariableW(L"FLUXSTREAM_STARTUP_TEST", value, std::size(value));
    if (!length || length >= std::size(value))
        return nullptr;
    const std::wstring_view test(value, length);
    if (host && test == L"init_failure") {
        startup::failure("test_device_init", E_FAIL);
        return "test_init_failure";
    }
    if (!host && test == L"early_exit")
        return "test_early_exit";
    return nullptr;
}

const FrApi& bridge()
{
    // Only RTC modes load the DLL. Keep it resident until process exit so SDK
    // thread-local destructors can complete after the peer is released.
    static const auto library = LoadLibraryExW(L"flux_rtc.dll", nullptr,
        LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!library)
        throw BridgeFailure{"rtc_bridge_unavailable"};
    const auto entry = std::bit_cast<FrEntry>(GetProcAddress(library, "flux_rtc_v5"));
    if (!entry)
        throw BridgeFailure{"rtc_bridge_version"};
    return *entry();
}

// Only the software VP8 comparison path maps a full BGRA frame.
struct TestSource {
    Device gpu;
    std::optional<ColorConverter> converter;
    Canvas canvas;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture, staging;
    Microsoft::WRL::ComPtr<IDXGISurface> surface;

    explicit TestSource(RtcH264* media) : gpu(media ? media->device() : create_device())
    {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = media ? FR_WIDTH : width;
        desc.Height = media ? FR_HEIGHT : height;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        winrt::check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, &texture));
        winrt::check_hresult(texture.As(&surface));
        if (media) {
            converter.emplace(gpu, desc.Width, desc.Height);
            return;
        }
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        winrt::check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, &staging));
    }

    bool push(const FrApi& api, FrPeer* peer, RtcH264* media, unsigned frame, std::uint8_t* pixels)
    {
        canvas.render(surface.Get(), frame, 0, 1337);
        if (media)
            return media->submit(api, peer, converter->convert(texture.Get()), frame, {});
        gpu.context->CopyResource(staging.Get(), texture.Get());
        MappedRead map(gpu, staging.Get(), ReadArea::BgraFrame);
        const auto bytes = static_cast<const std::uint8_t*>(map.view.pData);
        for (unsigned y = 0; y < height; ++y)
            std::memcpy(pixels + y * stride, bytes + y * map.view.RowPitch, stride);
        if (!api.push_frame(peer, pixels, now_us()))
            throw std::runtime_error("VP8 source conversion failed");
        return true;
    }
};

// Windows runs a modal message loop while dragging a window. Keep the video
// source on its own thread and exchange only the newest preview with the UI.
class HostFeed {
public:
    HostFeed(const FrApi& api, FrPeer* peer, RtcH264* media, RtcCapture capture, unsigned fps, RtcInput& input)
        : latest(media ? 0 : stride * height), worker([this, &api, peer, media, capture, fps, &input](std::stop_token stop) {
            try {
                winrt::init_apartment(winrt::apartment_type::multi_threaded);
                if (capture) {
                    // Publish marker read counts along with the captured frame.
                    // The codec queue tracks its own reads on the same device.
                    auto device = media->device();
                    device.reads = std::make_shared<ReadTotals>();
                    ColorConverter converter(device, FR_WIDTH, FR_HEIGHT, fps);
                    capture(device, fps, stop, media->ai(), [&] { return input.snapshot(); },
                        [&](ID3D11Texture2D* image, unsigned content, Micros draw, Micros wgc, Micros received,
                            const roi::View& view) {
                        if (media->submit(api, peer, converter.convert(image), content, {draw, wgc, received, view})) {
                            std::lock_guard lock(mutex);
                            if (!first)
                                first = now_us();
                            ++submitted;
                            marker = content;
                            reads = *device.reads;
                        }
                    });
                    std::lock_guard lock(mutex);
                    reads = *device.reads;
                    closed = true;
                    return;
                }
                TestSource source(media);
                std::vector<std::uint8_t> image(latest.size());
                Cadence cadence(now_us(), 30);
                unsigned frame = 0;
                while (!stop.stop_requested()) {
                    if (cadence.due(now_us()) && source.push(api, peer, media, frame + 1, image.data())) {
                        ++frame;
                        std::lock_guard lock(mutex);
                        if (!first)
                            first = now_us();
                        submitted = frame;
                        image.swap(latest);
                    }
                    std::this_thread::sleep_for(std::chrono::microseconds(cadence.deadline() - now_us()));
                }
            } catch (...) {
                std::lock_guard lock(mutex);
                error = std::current_exception();
            }
        })
    {}

    bool poll(std::vector<std::uint8_t>& pixels, unsigned& frames, Micros& firstTime, unsigned& content)
    {
        std::lock_guard lock(mutex);
        check_end();
        if (frames == submitted)
            return false;
        frames = submitted;
        if (marker)
            content = marker;
        firstTime = first;
        pixels.swap(latest);
        return true;
    }

    ReadTotals capture_reads()
    {
        std::lock_guard lock(mutex);
        return reads;
    }

    std::atomic_bool closed = false;

    // Call under the producer lock or after join. An error observed by poll
    // must not be reclassified as a late capture failure during teardown.
    void check_end()
    {
        if (error)
            std::rethrow_exception(std::exchange(error, {}));
    }

    unsigned finish()
    {
        worker.request_stop();
        worker.join();
        return submitted;
    }

private:
    std::mutex mutex;
    std::vector<std::uint8_t> latest;
    ReadTotals reads;
    unsigned submitted = 0, marker = 0;
    Micros first = 0;
    std::exception_ptr error;
    std::jthread worker;
};

struct Report {
    bool host;
    fs::path directory;
    bool snapshot, h264;
    RtcReceiverFactory createReceiver;
    RtcCapture capture;
    bool hardware;
    unsigned fps;
    fs::path plan;
    roi::Mode aiMode;
    unsigned replayBudget, vbvFrames;
    ReadTotals reads{};
    unsigned presented = 0, stale = 0;
    unsigned poolDrops = 0, changes = 0, outstanding = 0;
    Micros start = now_us(), connected = 0, first = 0, firstPresent = 0, verified = 0;
    unsigned frames = 0, marker = 0, candidatesIn = 0, candidatesOut = 0;
    FrStatus stats{};
    bool inputAuthorized = false, inputDragging = false;
    unsigned inputKeys = 0;
    std::size_t inputPending = 0;
    bool aiPending = false, aiPendingAtClose = false, aiSelected = false, aiSelectedAtClose = false, drained = false;
    std::string_view aiFailure;
    const char* terminalError = nullptr;

    fs::path file(const char* suffix) const
    {
        return directory / ((host ? std::string("host") : std::string("viewer")) + suffix);
    }

    void write(const char* reason, bool success = true) const
    {
        if (directory.empty())
            return;
        const char* state = !success || !verified ? "failed" : reason ? "disconnected" : "live";
        std::ofstream out;
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out.open(file(".json"));
        out << std::format(
            "{{\"role\":\"{}\",\"transport\":\"webrtc\",\"state\":\"{}\",\"reason\":\"{}\","
            "\"width\":{},\"height\":{},\"target_fps\":{},\"codec\":\"{}\",\"dtls_srtp\":{},"
            "\"connected_ms\":{},\"first_frame_ms\":{},\"verified_ms\":{},"
            "\"frames\":{},\"pixel_frame\":{},\"rtp_frames\":{},\"rtp_bytes\":{},"
            "\"cpu_frame_readbacks\":{},\"ice_in\":{},\"ice_out\":{},"
            "\"channel_open\":{},\"control_ok\":{},\"messages_sent\":{},\"messages_received\":{},",
            host ? "host" : "viewer", state, reason ? reason : "",
            h264 ? FR_WIDTH : width, h264 ? FR_HEIGHT : height, fps,
            stats.vp8 ? "VP8" : stats.h264 ? "H264" : "unknown", bool(stats.dtls), connected / 1e3, first / 1e3, verified / 1e3,
            frames, marker, stats.frames, stats.bytes, h264 ? reads.frames : host ? frames : 0, candidatesIn, candidatesOut,
            bool(stats.channel), bool(stats.control), stats.messages_sent, stats.messages_received);
        if (reason)
            out << std::format("\"exit_kind\":\"{}\",", exit_kind(reason));
        if (h264) {
            out << std::format(
                "\"implementation\":\"{}\",\"profile_level_id\":\"{}\",\"packetization_mode\":{},"
                "\"codec_frames\":{},\"idrs\":{},\"set_rates_calls\":{},\"applied_bps\":{},"
                "\"to_i420\":{},\"scaled\":{},\"pool_drops\":{},\"reconfigurations\":{},\"leased\":{},",
                stats.implementation_verified ? (host ? "NVENC" : hardware ? "D3D11VA" : "FFmpeg software") : "unknown",
                stats.h264 ? (fps == 60 ? "64002a" : "640028") : "unknown", stats.h264 ? 1 : -1, stats.codec_frames,
                stats.idrs, stats.rate_calls, stats.applied_bps, stats.to_i420, stats.scaled,
                poolDrops, changes, outstanding);
        }
        if (hardware) {
            if (reason)
                out << std::format(
                    "\"input_authorized\":{},\"input_keys\":{},\"input_dragging\":{},\"input_pending\":{},"
                    "\"ai_pending_at_close\":{},\"ai_pending\":{},\"ai_selected_at_close\":{},\"ai_selected\":{},"
                    "\"ai_failure\":\"{}\","
                    "\"drained\":{},",
                    inputAuthorized, inputKeys, inputDragging, inputPending,
                    aiPendingAtClose, aiPending, aiSelectedAtClose, aiSelected, aiFailure, drained);
            if (!host)
                out << "\"first_present_ms\":" << (firstPresent ? std::format("{}", firstPresent / 1e3) : "null") << ',';
            out << std::format(
                "\"motion_open\":{},\"format\":\"{}\",\"cpu_frame_bytes\":{},\"markers\":{},\"marker_bytes\":{},\"presented\":{},"
                "\"stale_surfaces\":{},\"jitter_buffer_delay_us\":{},\"jitter_emitted\":{},\"processing_delay_us\":{},"
                "\"frames_dropped\":{},\"rtt_us\":{},\"packets_lost\":{},\"retransmitted_packets\":{},",
                bool(stats.motion), stats.implementation_verified ? (host ? "NV12" : "AV_PIX_FMT_D3D11") : "unknown",
                reads.frameBytes, reads.markers, reads.markerBytes, presented, stale,
                stats.jitter_buffer_delay_us, stats.jitter_emitted, stats.processing_delay_us,
                stats.frames_dropped, stats.rtt_us, stats.packets_lost, stats.retransmitted_packets);
        }
        // Ports are transient loopback endpoints for cross-checking reports.
        // Never serialize session identifiers, candidate lines, SDP or credentials.
        if (stats.local_port && stats.remote_port)
            out << std::format(
                "\"selected_pair\":{{\"state\":\"succeeded\",\"protocol\":\"udp\","
                "\"local_type\":\"host\",\"remote_type\":\"host\","
                "\"local_ip\":\"127.0.0.1\",\"remote_ip\":\"127.0.0.1\","
                "\"local_port\":{},\"remote_port\":{}}}}}\n", stats.local_port, stats.remote_port);
        else
            out << "\"selected_pair\":null}\n";
        out.close();
    }
};

class Session {
public:
    Session(Report& report, RtcPanel& panel, std::wstring_view name)
        : r(report), panel(panel), input(r.host, panel.input()), pipe(name, r.host),
          state(r.host, r.host ? static_cast<std::uint64_t>(r.start) : 0),
          api(bridge()), peer(nullptr, api.destroy),
          pixels(!r.h264 ? stride * height : r.host || r.hardware ? 0 : FR_WIDTH * FR_HEIGHT * 4)
    {}

    ~Session()
    {
        if (source)
            r.frames = source->finish();
        peer.reset(); // Drain native frame references while the texture pool is alive.
        sample_media();
        if (media) {
            auto& ai = media->ai();
            r.aiPendingAtClose = ai.pending();
            r.aiSelectedAtClose = ai.selected();
            ai.close();
            r.aiPending = ai.pending();
            r.aiSelected = ai.selected();
            r.aiFailure = ai.failure();
        }
        // A late capture error can race a pipe close. Observe the joined
        // producer and encoder before classifying the final report.
        try {
            if (media)
                media->drain();
            r.drained = !r.outstanding && !r.aiPending && !r.aiSelected &&
                        !r.inputAuthorized && !r.inputDragging && !r.inputKeys && !r.inputPending;
        } catch (...) {
            r.terminalError = "encoder_drain_failed";
        }
        try {
            if (source)
                source->check_end();
        } catch (const RenderFailure& error) {
            r.terminalError = error.reason;
        } catch (...) {
            if (!r.terminalError)
                r.terminalError = "capture_failed";
        }
        if (lost_device())
            r.terminalError = "device_lost";
    }

    const char* run()
    {
        if (r.hardware)
            input.open(r.directory);
        const char* reason;
        try {
            reason = stream();
        } catch (...) {
            // A broken pipe can unwind the loop without a close message.
            close_input();
            throw;
        }
        close_input();
        if (std::string_view(reason) == "local_close" && sharedSession)
            notify_close(true);
        return reason;
    }

private:
    void close_input()
    {
        if (!r.hardware)
            return;
        input.close();
        r.inputAuthorized = input.authorized();
        r.inputDragging = input.dragging();
        r.inputKeys = input.keys();
        r.inputPending = input.pending();
    }

    bool lost_device() const
    {
        const Device* gpu = media ? &media->device() : panel.native_device();
        if (!gpu)
            return false;
        const auto hr = gpu->device->GetDeviceRemovedReason();
        if (SUCCEEDED(hr))
            return false;
        startup::failure("session_device_removed", hr, gpu->device.Get());
        return true;
    }

    // A named-pipe server can discard an unread stop when it disconnects.
    // Echo a validated stop and briefly allow the peer to consume it.
    void notify_close(bool initiate)
    {
        try {
            pipe.send({SignalKind::stop, state.session()});
            if (!initiate)
                return;
            const auto until = now_us() + 250'000;
            while (now_us() < until) {
                if (pipe.readable()) {
                    const auto reply = pipe.receive();
                    if (reply.kind == SignalKind::stop && reply.session == state.session())
                        return;
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
            }
        } catch (const PipeClosed&) {
            // A concurrent close or timeout cannot change local intent.
        }
    }

    const char* stream()
    {
        while (!pipe.connected()) {
            if (!panel.pump())
                return "local_close";
            if (now_us() - r.start > 10'000'000 && (!r.directory.empty() || !r.host))
                return "signaling_timeout";
            wake.wait(20'000);
        }
        if (r.hardware && !r.directory.empty()) {
            startup::mark("pipe_connected");
            if (const auto reason = startup_test(r.host))
                return reason;
        }
        status.phase = RtcPhase::connecting;
        panel.update(status);
        const auto start = now_us();
        FrH264 callbacks{};
        if (r.h264) {
            try {
                if (r.hardware && !r.directory.empty())
                    trace.open(r.directory, r.host);
                if (r.host) {
                    media.emplace(r.directory, r.fps, r.hardware,
                                  RtcH264::AiOptions{r.plan, r.aiMode, r.snapshot || r.aiMode == roi::Mode::test,
                                                     r.vbvFrames});
                    callbacks = media->callbacks();
                } else {
                    if (r.hardware) {
                        frameReady.attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
                        if (!frameReady)
                            winrt::throw_last_error();
                    }
                    receiver = r.createReceiver(panel.native_device(), r.fps, frameReady.get());
                    callbacks = receiver->callbacks();
                }
            } catch (const std::ios_base::failure&) {
                return "report_io";
            } catch (const RenderFailure&) {
                throw;
            } catch (const winrt::hresult_error& error) {
                if (display_device_lost(error.code(), nullptr)) {
                    startup::failure("codec_initialization", error.code());
                    return "device_lost";
                }
                throw;
            } catch (const std::exception&) {
                return r.host ? "nvenc_initialization" : r.hardware ? "d3d11va_initialization" : "ffmpeg_initialization";
            }
        }
        startup::mark("peer_create");
        peer.reset(api.create(r.host, r.h264 ? &callbacks : nullptr));
        if (!peer)
            return "peer_creation";
        startup::mark("peer_created");
        if (r.host && startup::test("pre_offer")) {
            startup::mark("test_pre_offer_close");
            return "local_close";
        }
        Micros nextStats = 0;
        VideoProgress progress{start};
        bool readyWritten = false, texturePulled = false;
        while (panel.pump()) {
            for (int n = 0; n < 8 && pipe.readable(); ++n) {
                auto incoming = pipe.receive();
                if (incoming.kind == SignalKind::candidate)
                    ++r.candidatesIn;
                auto accepted = state.accept(std::move(incoming));
                sharedSession = true;
                for (auto& signal : accepted) {
                    if (signal.kind == SignalKind::stop) {
                        notify_close(false);
                        return "peer_close";
                    }
                    // Lab-only close after both sides know the session but before
                    // installing the remote SDP can make the transport live.
                    if (!r.connected && startup::test(r.host ? "negotiation_host" : "negotiation_viewer") &&
                        signal.kind == (r.host ? SignalKind::answer : SignalKind::offer)) {
                        startup::mark("test_close_during_negotiation");
                        return "local_close";
                    }
                    apply(signal);
                }
            }

            const auto now = now_us();
            FrSignal event;
            FrStatus current{};
            api.poll(peer.get(), &event, &current, now >= nextStats);
            if (now >= nextStats) {
                if (r.hardware && lost_device())
                    return "device_lost";
                nextStats = now + 150'000;
            }
            if (current.error[0]) {
                r.stats = current;
                return r.stats.error;
            }
            if (current.connection == FR_FAILED)
                return "ice_failed";
            if (current.connection == FR_DISCONNECTED)
                return "peer_disconnected";
            r.stats = current;
            if (event.kind == FR_REMOTE_READY) {
                for (const auto& signal : state.remote_ready())
                    apply(signal);
            } else if (event.kind != FR_NONE) {
                const auto kind = event.kind == FR_OFFER ? SignalKind::offer :
                                  event.kind == FR_ANSWER ? SignalKind::answer : SignalKind::candidate;
                pipe.send({kind, state.session(), event.text, event.mid, event.line});
                sharedSession = true;
                if (kind == SignalKind::candidate)
                    ++r.candidatesOut;
            }
            if (current.connection == FR_CONNECTED && !r.connected) {
                const auto connected = now_us();
                r.connected = connected - r.start;
                startup::mark("ice_connected", {}, connected);
                if (r.host)
                    source.emplace(api, peer.get(), media ? &*media : nullptr, r.capture, r.fps, input);
            }
            FrDecoded native{};
            Micros pulledAt = 0;
            if (source) {
                Micros first{};
                if (source->poll(pixels, r.frames, first, r.marker)) {
                    r.first = first - r.start;
                    if (!r.h264)
                        update_image();
                }
                if (source->closed)
                    return "local_close";
            } else if (!r.host) {
                // Drain in-flight frames while paused. Wait for a new picture
                // before restoring the connected badge after a resume.
                const int pulled = r.hardware ? api.pull_native(peer.get(), &native, &r.frames)
                                              : api.pull_frame(peer.get(), pixels.data(), &r.frames);
                if (pulled < 0)
                    return "unexpected_decoded_frame";
                if (pulled) {
                    pulledAt = now_us();
                    if (r.hardware) {
                        if (!texturePulled) {
                            startup::mark("texture_pulled", {}, pulledAt);
                            texturePulled = true;
                        }
                        if (!current.paused && !r.first)
                            r.first = pulledAt - r.start;
                    } else if (!current.paused) {
                        update_image();
                        progress.observe(pulledAt, true);
                    }
                }
            }
            status.pair = current.local_port && current.remote_port;
            status.channel = current.channel != 0;
            status.control = current.control != 0;
            status.frames = r.frames;
            status.first_ms = static_cast<unsigned>(r.first / 1000);
            status.paused = current.paused != 0;
            if (media)
                status.ai = media->ai().status();
            if (!r.host && status.paused)
                progress.pause(now);
            status.budget_bps = budget;
            status.replay = r.replayBudget != 0;
            status.applied_bps = current.applied_bps;
            status.idrs = current.idrs;
            status.encoded = current.codec_frames;
            status.readbacks = current.to_i420;
            const bool codec = r.h264 ? current.h264 && current.implementation_verified &&
                current.codec_frames && current.idrs : current.vp8;
            const bool live = current.connection == FR_CONNECTED && status.pair &&
                codec && current.dtls && current.frames && current.bytes &&
                status.channel && status.control && (!r.hardware || current.motion) &&
                (r.marker || (r.h264 && r.host) || native.texture) &&
                (!progress.resuming || status.paused || native.texture);
            status.phase = live ? RtcPhase::live : RtcPhase::connecting;
            const auto command = panel.take_key();
            if (r.hardware && !input.poll(api, peer.get(), status, command))
                return "input_protocol";
            panel.update(status);
            trace.stats(now, current);
            if (r.hardware && !r.host) {
                if (live && native.texture && !status.paused) {
                    const auto shown = panel.present_native(static_cast<ID3D11Texture2D*>(native.texture));
                    r.stale += shown.stale;
                    progress.observe(pulledAt, shown.present != 0, shown.minimized);
                    if (progress.resuming) {
                        status.phase = RtcPhase::connecting;
                        panel.update(status);
                    }
                    if (shown.present) {
                        r.marker = shown.frame;
                        ++r.presented;
                        trace.frame(native, pulledAt, shown);
                        input.presented(shown);
                    }
                }
            }
            if (!r.verified && live && (!r.hardware || r.marker)) {
                const auto verified = now_us();
                r.verified = verified - r.start;
                startup::mark("verified", {}, verified);
                if (r.host && r.h264 && !r.directory.empty()) {
                    commands.exceptions(std::ios::failbit | std::ios::badbit);
                    commands.open(r.file("-commands.csv"));
                    commands << "time_us,event,budget_bps\n" << now_us() << ",start," << budget << std::endl;
                }
            }
            if (live && command == VK_F9 && r.snapshot)
                panel.snapshot(r.file("-interaction.png"));
            if (live && command && command != VK_F8 && command != VK_F9 && !control(command))
                return "encoder_control_failed";
            // Keep first-frame timing independent of the later diagnostic PNG.
            if (live && r.verified && !readyWritten && !r.directory.empty() && (!r.snapshot || r.frames >= 30)) {
                if (r.snapshot)
                    panel.snapshot(r.file(".png"));
                sample_media();
                r.write(nullptr);
                std::ofstream ready;
                ready.exceptions(std::ios::failbit | std::ios::badbit);
                ready.open(r.file(".ready"));
                ready << "live";
                ready.close();
                readyWritten = true;
            }
            if (!r.verified && now - start >= 12'000'000) {
                if (!r.connected) return "ice_timeout";
                if (!status.control || (r.hardware && !current.motion)) return "control_timeout";
                if (!r.first || (!(r.h264 && r.host) && !r.marker)) return "video_timeout";
                if (r.h264 && !current.implementation_verified) return "codec_implementation";
                return "stats_timeout";
            }
            if (r.verified && !r.host && progress.stalled(now))
                return "video_stalled";
            wake.wait(event.kind == FR_NONE ? 5'000 : 1, frameReady.get());
        }
        return "local_close";
    }

    bool control(unsigned command)
    {
        const auto now = now_us();
        const char* event = "budget";
        if (command == VK_F7 && media) {
            media->ai().toggle();
            event = "toggle_ai";
        } else if (command == 'R') {
            if (status.paused)
                return true;
            event = "request_key";
            if (!api.request_key(peer.get()))
                return false;
        } else {
            if (command == VK_SPACE) {
                if (media)
                    media->ai().invalidate();
                event = status.paused ? "resume" : "pause";
                if (!api.set_budget(peer.get(), status.paused ? budget : 0))
                    return false;
            } else {
                const auto reading = r.replayBudget ? r.replayBudget : 2'000'000u;
                budget = command == '1' ? FR_MAX_BPS : command == '2' ? reading : 4'000'000;
                if (!status.paused && !api.set_budget(peer.get(), budget))
                    return false;
            }
        }
        if (commands.is_open())
            commands << now << ',' << event << ',' << (command == VK_SPACE && !status.paused ? 0 : budget)
                     << std::endl;
        return true;
    }

    void sample_media()
    {
        if (receiver) {
            r.outstanding = receiver->in_use();
            r.poolDrops = receiver->dropped();
            if (const auto returned = trace.first_returned())
                r.firstPresent = returned - r.start;
            if (const auto gpu = panel.native_device())
                r.reads = *gpu->reads;
        }
        if (!media)
            return;
        r.reads = media->readbacks();
        if (source && r.hardware) {
            const auto captured = source->capture_reads();
            r.reads.frames += captured.frames;
            r.reads.frameBytes += captured.frameBytes;
            r.reads.markers = captured.markers;
            r.reads.markerBytes = captured.markerBytes;
        }
        r.poolDrops = media->dropped();
        r.changes = media->changes();
        r.outstanding = media->in_use();
    }

    void apply(const Signal& signal)
    {
        // SignalState has already checked lengths, session, direction and ICE policy.
        FrSignal event;
        event.kind = signal.kind == SignalKind::offer ? FR_OFFER :
                     signal.kind == SignalKind::answer ? FR_ANSWER : FR_ICE;
        event.line = signal.line;
        std::memcpy(event.text, signal.text.c_str(), signal.text.size() + 1);
        std::memcpy(event.mid, signal.mid.c_str(), signal.mid.size() + 1);
        api.input(peer.get(), &event);
    }

    void update_image()
    {
        if (!r.first)
            r.first = now_us() - r.start;
        if (const auto value = sample_marker(pixels.data(), r.h264 ? FR_WIDTH * 4 : stride).value; value && !value->epoch)
            r.marker = value->frame;
        panel.image(pixels.data());
    }

    Report& r;
    RtcPanel& panel;
    RtcInput input;
    SignalPipe pipe;
    SignalState state;
    // A Host id is private until the first message crosses this pipe.
    bool sharedSession = false;
    const FrApi& api;
    winrt::handle frameReady;
    ReceiverTrace trace;
    std::unique_ptr<RtcReceiver> receiver;
    std::optional<RtcH264> media;
    std::unique_ptr<FrPeer, void(*)(FrPeer*)> peer;
    std::vector<std::uint8_t> pixels;
    std::optional<HostFeed> source;
    RtcStatus status;
    unsigned budget = FR_MAX_BPS;
    std::ofstream commands;
    Wakeup wake;
};

const wchar_t* describe(std::string_view code)
{
    if (code == "peer_close")
        return L"对端已关闭会话，按 Esc 退出后可重新连接";
    if (code == "peer_disconnected" || code == "signaling_closed")
        return L"连接意外中断，控制权限已清除。请退出后重新连接。";
    if (code == "device_lost")
        return L"显卡设备失效。请确认桌面恢复后，再重新连接。";
    if (code == "viewer_initialization" || code == "graphics_error")
        return L"显示设备初始化或绘制失败。请检查显卡状态。";
    if (code == "render_target_lost")
        return L"画面重建失败。请退出后重新连接。";
    if (code == "capture_failed")
        return L"采集失败，本次连接已结束。请检查显卡状态。";
    if (code == "encoder_drain_failed" || code == "cleanup_incomplete")
        return L"资源清理异常。请检查诊断记录。";
    if (code == "signaling_timeout")
        return L"未找到同名会话，请检查两端的启动参数";
    if (code == "signaling_io_timeout")
        return L"信令收发超时，按 Esc 退出后可重新连接";
    if (code == "invalid_signaling")
        return L"收到无效信令，会话已停止";
    if (code == "rtc_bridge_unavailable" || code == "rtc_bridge_version")
        return L"请使用与程序一起构建的 flux_rtc.dll 并放在同一目录。";
    if (code == "report_io")
        return L"无法写入诊断文件，请检查输出目录和可用空间。";
    if (code == "video_format_mismatch" || code == "h264_fmtp_mismatch")
        return L"两端视频格式不匹配，请检查运行模式和帧率。";
    if (code == "nvenc_initialization" || code == "nvenc_submit_failed")
        return L"NVENC 硬编码不可用。检查显卡和驱动，或在两端使用 --rtc 测试 VP8。";
    if (code == "d3d11va_initialization" || code == "d3d11va_decode_failed")
        return L"D3D11VA 硬解码失败。请检查显卡和驱动，或在两端使用 --rtc-h264 测试软件解码。";
    if (code == "ffmpeg_initialization" || code == "ffmpeg_decode_failed")
        return L"FFmpeg 未能解码 H.264，请检查构建依赖和码流。";
    if (code == "invalid_name")
        return L"会话名仅支持英文字母、数字、短横线和下划线";
    if (code == "ice_timeout" || code == "ice_failed" || code == "loopback_gathering_empty")
        return L"无法建立本机 UDP 回环连接";
    if (code == "input_protocol")
        return L"画布控制通道异常，会话已停止";
    if (code == "control_timeout")
        return L"控制通道未在规定时间内应答";
    if (code == "video_timeout" || code == "video_stalled")
        return L"视频帧接收超时";
    return L"未能验证本机 WebRTC 会话，请检查终端诊断信息";
}

const char* connect(Report& report, RtcPanel& panel, std::wstring_view name)
{
    try {
        Session session(report, panel, name);
        return session.run();
    } catch (const RenderFailure& failure) {
        return failure.reason;
    } catch (const BridgeFailure& failure) {
        return failure.reason;
    } catch (const std::ios_base::failure&) {
        return "report_io";
    } catch (const PipeTimeout&) {
        return "signaling_io_timeout";
    } catch (const PipeClosed&) {
        return "signaling_closed";
    } catch (const ProtocolError&) {
        return "invalid_signaling";
    } catch (const winrt::hresult_error& e) {
        const auto gpu = panel.native_device();
        startup::failure("graphics_error", e.code(), gpu ? gpu->device.Get() : nullptr);
        std::fprintf(stderr, "Graphics failure %lx %ls\n", static_cast<long>(e.code()), e.message().c_str());
        return display_device_lost(e.code(), gpu ? gpu->device.Get() : nullptr) ? "device_lost" : "graphics_error";
    } catch (const std::invalid_argument&) {
        return "invalid_name";
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Initialization: %s\n", e.what());
        return "rtc_initialization_or_io";
    }
}

} // namespace

int run_rtc(int argc, wchar_t** argv, RtcReceiverFactory createReceiver, RtcCapture capture, unsigned replayBudget)
{
    const auto entry = now_us();
    const bool host = !createReceiver;
    const bool hardware = std::wstring_view(argv[1]) == L"--rtc-gpu";
    const bool h264 = hardware || std::wstring_view(argv[1]) == L"--rtc-h264";
    const int dirIndex = hardware ? 4 : 3;
    const std::wstring_view rate = hardware && argc >= 4 ? argv[3] : L"30";
    const std::wstring_view last = argc > dirIndex ? argv[argc - 1] : L"";
    const bool singleVbv = last == L"--lab-vbv-one";
    const auto aiMode = last == L"--ai-test" ? roi::Mode::test :
                        last == L"--observe" ? roi::Mode::observe :
                        last == L"--half-rate" ? roi::Mode::half_rate : roi::Mode::apply;
    if (aiMode != roi::Mode::apply || singleVbv)
        --argc;
    const bool ai = argc >= dirIndex + 2 && std::wstring_view(argv[argc - 2]) == L"--ai";
    const wchar_t* plan = ai ? argv[argc - 1] : L"";
    if (ai)
        argc -= 2;
    if ((ai && (!host || !hardware || !*plan)) || (aiMode != roi::Mode::apply && (!ai || argc <= dirIndex)) ||
        (singleVbv && (!ai || rate != L"60" || argc <= dirIndex)) ||
        (argc > dirIndex && std::wstring_view(argv[dirIndex]).starts_with(L"--")) ||
        argc < dirIndex || argc > dirIndex + 2 || (rate != L"30" && rate != L"60") ||
        (argc == dirIndex + 2 && std::wstring_view(argv[dirIndex + 1]) != L"--snapshot")) {
        std::puts("Host|Viewer --rtc[-h264] NAME [DIRECTORY [--snapshot]] | --rtc-gpu NAME 30|60 [DIRECTORY [--snapshot]] [Host: --ai PLAN [--ai-test|--observe|--half-rate|--lab-vbv-one]]");
        return 2;
    }
    try {
        Report report{host, argc > dirIndex ? argv[dirIndex] : L"", argc == dirIndex + 2, h264,
                      createReceiver, hardware ? capture : nullptr, hardware, rate == L"60" ? 60u : 30u, plan, aiMode,
                      replayBudget, singleVbv ? 1u : 2u};
        if (argc > dirIndex && !fs::is_directory(report.directory))
            throw std::invalid_argument("Missing output directory");
        if (hardware && !report.directory.empty())
            startup::open(report.directory, host, entry);
        winrt::check_bool(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2));
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        std::optional<RtcPanel> panel;
        const char* reason;
        try {
            panel.emplace(host, h264, hardware ? report.fps : 0);
            panel->show();
            reason = connect(report, *panel, argv[2]);
        } catch (const RenderFailure& failure) {
            report.drained = true; // Panel setup failed before a session or input queue existed.
            reason = failure.reason;
        } catch (const winrt::hresult_error& failure) {
            report.drained = true;
            startup::failure("panel_init", failure.code());
            reason = display_device_lost(failure.code(), nullptr) ? "device_lost" : "graphics_error";
        }
        if (report.terminalError)
            reason = report.terminalError;
        else if (hardware && report.verified && !report.drained && clean_exit(reason, true, true))
            reason = "cleanup_incomplete";
        const bool local = std::string_view(reason) == "local_close";
        const bool success = clean_exit(reason, report.verified != 0, report.directory.empty());
        report.write(reason, success);
        if (!success)
            std::fprintf(stderr, "RTC: %s\n", reason);
        if (!local && panel) {
            RtcStatus result;
            result.phase = success ? RtcPhase::disconnected : RtcPhase::failed;
            result.reason = describe(reason);
            panel->update(result);
            if (report.snapshot)
                panel->snapshot(report.file("-closed.png"));
            if (report.directory.empty()) {
                while (panel->pump())
                    MsgWaitForMultipleObjectsEx(0, nullptr, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            }
        }
        startup::mark("exit", reason);
        return success ? 0 : 1;
    } catch (const winrt::hresult_error& e) {
        startup::failure("startup_or_report_failure", e.code());
    } catch (...) {
    }
    startup::mark("exit", "startup_or_report_failure");
    std::fputs("RTC: startup_or_report_failure\n", stderr);
    return 1;
}
} // namespace flux
