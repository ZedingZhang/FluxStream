#include "local_video.h"
#include "encode_lab.h"
#include "video/annex_b.h"

#include <format>
#include <utility>

namespace flux {
namespace fs = std::filesystem;

LocalVideo::LocalVideo(const Device& gpu, std::wstring_view name, unsigned h,
                       fs::path directory, unsigned seed)
    : width(h == 720 ? 1280u : 1920u), height(h), seed(seed), gpu_(gpu),
      directory_(std::move(directory)), pipe_(name, true), color_(gpu, width, height),
      encoder_(gpu, {width, height, h == 720 ? 4'000'000u : 8'000'000u, 30}),
      retained_(bgra_surface(gpu, width, height))
{
    latest_.kind = Kind::video;
    latest_.width = width;
    latest_.height = height;
    if (!directory_.empty()) {
        log_.exceptions(std::ios::failbit | std::ios::badbit);
        log_.open(directory_ / "host.csv");
        log_ << "session,frame,content,epoch,idr,replay,width,height,source_us,wgc_us,capture_us,"
                "media_us,submit_us,encoded_us,write_us,bytes\n";
    }
}

void LocalVideo::mark_drawn(std::uint32_t frame)
{
    draws_[frame % draws_.size()] = {frame, now_us()};
}

void LocalVideo::capture(ID3D11Texture2D* texture, std::uint32_t content, Micros wgc, Micros received)
{
    if (content <= latest_.content)
        return;
    const auto stamp = draws_[content % draws_.size()];
    if (stamp.frame != content || stamp.time > received)
        throw std::runtime_error("Capture has no matching source timestamp");
    // The WGC texture is reused. Retain a complete, independently owned image
    // so reconnecting to a motionless window never depends on another paint.
    gpu_.context->CopyResource(retained_.Get(), texture);
    if (ready_ && dirty_)
        ++overwritten_;
    dirty_ = true;
    latest_.content = content;
    latest_.source_us = stamp.time;
    latest_.capture_us = received;
    latestWgc_ = wgc;
}

void LocalVideo::detach()
{
    pipe_.disconnect();
    session_ = 0;
    ready_ = forceIdr_ = false;
}

void LocalVideo::send(AccessUnit unit)
{
    auto message = std::exchange(pending_, Message{});
    if (unit.frame != message.frame)
        throw std::runtime_error("Out-of-order pipe access unit");
    if (message.session != session_)
        return; // The peer left while this picture was on the GPU.
    if ((message.idr && !unit.idr) || !nal_types(unit.bytes).complete(unit.idr))
        throw std::runtime_error("Missing IDR or incomplete access unit");
    message.idr = unit.idr;
    message.payload = std::move(unit.bytes);
    pipe_.send(message);
    const auto written = now_us();
    ++sent_;
    lastSent_ = message.content;
    if (log_.is_open()) {
        log_ << std::format("{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{}\n",
            message.session, message.frame, message.content, message.epoch, int(message.idr),
            int(message.replay), width, height, message.source_us, pendingWgc_, message.capture_us,
            message.media_us, unit.submit_us, unit.output_us, written, message.payload.size());
    }
}

void LocalVideo::poll()
{
    try {
        if (pending_.frame) {
            if (auto unit = encoder_.receive(false))
                send(std::move(*unit));
        }
        if (!pipe_.connected())
            return;
        if (!session_) {
            session_ = static_cast<std::uint64_t>(now_us());
            ++connections_;
        }
        if (pipe_.readable()) {
            if (pipe_.receive().kind != Kind::keyframe) {
                detach();
                return;
            }
            forceIdr_ = ready_ = true;
        }
        // Never drop an accepted reference picture. Limit submissions before
        // encoding, and keep only the newest candidate while a write is pending.
        if (!ready_ || pending_.frame || !latest_.content || (!forceIdr_ && !dirty_))
            return;
        Message next = latest_;
        next.session = session_;
        next.frame = ++sequence_;
        next.replay = lastSent_ == next.content;
        next.idr = forceIdr_ || next.replay;
        next.media_us = now_us();
        encoder_.submit(color_.convert(retained_.Get()), next.frame, next.idr);
        pending_ = std::move(next);
        pendingWgc_ = latestWgc_;
        dirty_ = forceIdr_ = false;
    } catch (const PipeClosed&) {
        detach();
    } catch (const ProtocolError&) {
        detach();
    }
}

bool LocalVideo::pause_source(bool interactivePause)
{
    if (directory_.empty())
        return interactivePause;
    if (!fs::exists(directory_ / "freeze") || fs::exists(directory_ / "resume"))
        return false;
    // The harness starts the restarts only after all motion and writes stop.
    if (!frozen_ && ready_ && !dirty_ && !pending_.frame && lastSent_ &&
        now_us() - latest_.capture_us >= 200'000) {
        log_.flush();
        std::ofstream signal;
        signal.exceptions(std::ios::badbit | std::ios::failbit);
        signal.open(directory_ / "frozen.txt");
        signal << lastSent_;
        signal.close();
        frozen_ = true;
    }
    return true;
}

void LocalVideo::finish()
{
    encoder_.finish();
    try {
        while (auto unit = encoder_.receive(true))
            send(std::move(*unit));
        if (ready_) {
            Message stop{};
            stop.kind = Kind::stop;
            pipe_.send(stop);
            // DisconnectNamedPipe can discard unread bytes. Wait for the
            // Viewer's acknowledgement under the same bounded I/O deadline.
            if (pipe_.receive().kind != Kind::stop)
                detach();
        }
    } catch (const PipeClosed&) {
        detach();
    } catch (const ProtocolError&) {
        detach();
    }
    if (log_.is_open()) {
        log_.close();
        const auto& reads = *gpu_.reads;
        std::ofstream summary;
        summary.exceptions(std::ios::badbit | std::ios::failbit);
        summary.open(directory_ / "host.json");
        summary << std::format(
            "{{\"sent\":{},\"connections\":{},\"overwritten\":{},\"cpu_frame_readbacks\":{},"
            "\"cpu_frame_bytes\":{},\"markers\":{},\"encoder\":{}}}\n",
            sent_, connections_, overwritten_, reads.frames, reads.frameBytes, reads.markers,
            encoder_.capabilities_json());
        summary.close();
    }
}

} // namespace flux
