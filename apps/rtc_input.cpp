#include "rtc_input.h"

#include <algorithm>
#include <format>

namespace flux {
namespace {
const char* name(Action action)
{
    constexpr const char* names[]{"grant", "revoke", "heartbeat", "clear", "down", "up",
                                  "move", "wheel", "key_down", "key_up", "text"};
    return names[static_cast<unsigned>(action)];
}

bool send(const FrApi& api, FrPeer* peer, const Input& event)
{
    FrInput packet{};
    packet.motion = event.action == Action::move;
    encode_input(event, packet.bytes);
    return api.send_input(peer, &packet) != 0;
}
} // namespace

void RtcInput::open(const std::filesystem::path& directory)
{
    close();
    viewer_.open(now_us());
    open_ = true;
    if (directory.empty())
        return;
    log_.exceptions(std::ios::badbit | std::ios::failbit);
    log_.open(directory / (host_ ? "host-input.csv" : "viewer-input.csv"));
    log_ << "time_us,event,epoch,seq,x,y," << (host_ ? "buttons,keys,response,characters" : "pixel_frame") << std::endl;
}

void RtcInput::record(const char* event, Micros time, unsigned seq, Point point, unsigned frame)
{
    if (!log_.is_open())
        return;
    // Never persist virtual key values or typed text.
    log_ << std::format("{},{},{},{},{},{},", time, event, epoch_, seq, point.x, point.y);
    if (host_) {
        const auto& view = canvas_.view();
        log_ << std::format("{},{},{},{}", int(view.dragging), canvas_.keys(), view.response, view.text.size());
    } else {
        log_ << frame;
    }
    log_ << std::endl;
}

CanvasInput RtcInput::snapshot()
{
    std::lock_guard lock(mutex_);
    return canvas_.expired(now_us()) ? CanvasInput{} : canvas_.view();
}

bool RtcInput::receive(const Input& event)
{
    const auto now = now_us();
    const auto action = event.action;
    const bool permission = action == Action::grant || action == Action::revoke;
    if (permission == host_)
        return false;
    if (host_) {
        {
            std::lock_guard lock(mutex_);
            if (!canvas_.apply(event, now))
                return true;
        }
        if (action != Action::heartbeat)
            record(name(action), now, event.seq, event.point);
    } else {
        if (!viewer_.authorize(event, now))
            return true;
        epoch_ = event.epoch;
        pending_.clear();
        response_ = latency_ = 0;
        record(name(action), now);
    }
    return true;
}

bool RtcInput::poll(const FrApi& api, FrPeer* peer, RtcStatus& status, unsigned command)
{
    if (!open_)
        return false;
    const auto now = now_us();
    const bool live = status.phase == RtcPhase::live && !status.paused;
    if (host_) {
        const bool timeout = canvas_.expired(now);
        const bool active = canvas_.view().epoch != 0;
        if (active && (timeout || !live || command == VK_F8 || command == VK_SPACE)) {
            {
                std::lock_guard lock(mutex_);
                canvas_.revoke();
            }
            record(timeout ? "timeout" : "revoke", now);
            if (!send(api, peer, {Action::revoke, epoch_, 0, 0, now}))
                return false;
        } else if (!active && live && command == VK_F8) {
            {
                std::lock_guard lock(mutex_);
                canvas_.grant(++epoch_, now);
            }
            record("grant", now);
            if (!send(api, peer, {Action::grant, epoch_, 0, 0, now}))
                return false;
        }
    }
    FrInput packet{};
    for (int i = 0; i < 64 && api.pull_input(peer, &packet); ++i) {
        const auto event = decode_input(packet.bytes, packet.motion != 0);
        if (!event || !receive(*event))
            return false;
    }
    if (host_) {
        const auto& view = canvas_.view();
        status.epoch = view.epoch;
        status.response = view.response;
        status.dragging = view.dragging;
        status.keys = canvas_.keys();
    } else {
        // Host may finish verification first. Do not record or replay any
        // user input until Viewer has actually presented a live picture.
        if (!live)
            picture_ = false;
        viewer_.set_ready(picture_, now);
        if (viewer_.epoch()) {
            for (const auto& event : viewer_.take(now_us())) {
                if (!send(api, peer, event))
                    return false;
                const auto action = event.action;
                if (action == Action::down || action == Action::text || action == Action::wheel) {
                    if (pending_.size() == 128)
                        pending_.pop_front();
                    pending_.push_back(event);
                }
                if (action != Action::heartbeat)
                    record(name(action), event.time, event.seq, event.point);
            }
        }
        status.epoch = viewer_.epoch();
        status.latency_ms = latency_;
    }
    return true;
}

void RtcInput::presented(RtcPanel::Presentation shown)
{
    if (!open_)
        return;
    picture_ = true;
    if (!viewer_.epoch() || shown.response <= response_)
        return;
    const auto found = std::find_if(pending_.begin(), pending_.end(),
        [&](const Input& e) { return e.seq == shown.response; });
    if (found == pending_.end())
        return;
    response_ = shown.response;
    latency_ = static_cast<unsigned>((shown.present - found->time + 500) / 1000);
    pending_.erase(pending_.begin(), found + 1);
    record("visible", shown.present, response_, {}, shown.frame);
}

void RtcInput::close()
{
    if (!open_)
        return;
    open_ = picture_ = false;
    {
        std::lock_guard lock(mutex_);
        canvas_.close();
    }
    viewer_.close();
    pending_.clear();
    epoch_ = response_ = latency_ = 0;
    record("close", now_us());
    if (log_.is_open())
        log_.close();
}
} // namespace flux
