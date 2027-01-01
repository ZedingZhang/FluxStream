#include "session/input.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <utility>

namespace flux {
namespace {
constexpr Micros lease = 1'500'000;
constexpr Micros heartbeat = 350'000;

bool valid(const Input& e)
{
    if (!e.epoch || e.time <= 0)
        return false;
    const bool empty = e.point == Point{} && !e.code;
    if (e.action == Action::grant || e.action == Action::revoke)
        return empty && !e.seq && !e.layout;
    if (!e.seq || !e.layout || e.point.x >= canvas_width || e.point.y >= canvas_height)
        return false;
    switch (e.action) {
    case Action::heartbeat:
    case Action::clear: return empty;
    case Action::down:
    case Action::up:
    case Action::move: return !e.code;
    case Action::wheel: {
        const auto steps = static_cast<std::int32_t>(e.code);
        return steps && steps >= -274 && steps <= 274; // signed 16-bit delta plus one partial notch
    }
    case Action::key_down:
    case Action::key_up: return e.point == Point{} && e.code && e.code < 256;
    case Action::text: return e.point == Point{} && (e.code == 8 ||
        (e.code >= 32 && e.code < 0xffff && (e.code < 0xd800 || e.code > 0xdfff)));
    default: return false;
    }
}
} // namespace

VideoRect fit_video(float width, float height)
{
    constexpr auto header = VideoRect::header, footer = VideoRect::footer;
    const auto scale = std::max(0.f, std::min(width / canvas_width, (height - header - footer) / canvas_height));
    const auto x = (width - scale * canvas_width) / 2;
    const auto y = (height - footer + header - scale * canvas_height) / 2;
    return {x, y, width - x, height - footer + header - y};
}

std::optional<Point> VideoRect::map(int x, int y, unsigned dpi) const
{
    if (!dpi)
        return {};
    const float px = x * 96.f / dpi, py = y * 96.f / dpi;
    if (px < left || py < top || px >= right || py >= bottom)
        return {};
    return Point{std::min(canvas_width - 1, static_cast<unsigned>((px - left) * canvas_width / (right - left))),
                 std::min(canvas_height - 1, static_cast<unsigned>((py - top) * canvas_height / (bottom - top)))};
}

// Fixed little-endian words. Never send C++ object padding or a process pointer.
void encode_input(const Input& e, std::span<std::uint8_t, 32> bytes)
{
    static_assert(std::endian::native == std::endian::little);
    const std::uint32_t words[]{0x014946u | (static_cast<unsigned>(e.action) << 24),
        e.epoch, e.seq, e.layout, e.point.x | (e.point.y << 16), e.code,
        static_cast<unsigned>(e.time), static_cast<unsigned>(e.time >> 32)};
    static_assert(sizeof(words) == bytes.extent);
    std::memcpy(bytes.data(), words, sizeof(words));
}

std::optional<Input> decode_input(std::span<const std::uint8_t, 32> bytes, bool motion)
{
    std::uint32_t words[8];
    std::memcpy(words, bytes.data(), sizeof(words));
    if ((words[0] & 0xffffff) != 0x014946 || (words[7] >> 31))
        return {};
    Input e{static_cast<Action>(words[0] >> 24), words[1], words[2], words[3],
            (static_cast<Micros>(words[7]) << 32) | words[6],
            {words[4] & 0xffff, words[4] >> 16}, words[5]};
    if (motion != (e.action == Action::move) || !valid(e))
        return {};
    return e;
}

void ViewerInput::open(Micros now)
{
    close();
    permissionSince_ = now;
}

void ViewerInput::close()
{
    *this = {};
}

bool ViewerInput::authorize(const Input& event, Micros now)
{
    // A new Host may reuse both the pipe name and epoch 1. Both endpoints
    // share QPC, so no grant or revoke may predate this connection.
    if (!permissionSince_ || !valid(event) || event.time < permissionSince_ || event.time > now)
        return false;
    if (event.action == Action::grant) {
        if (event.epoch <= lastEpoch_ || now - event.time >= lease)
            return false;
        epoch_ = lastEpoch_ = event.epoch;
    } else if (event.action == Action::revoke && event.epoch == epoch_) {
        epoch_ = 0;
    } else {
        return false;
    }
    permissionSince_ = event.time;
    layout_ = 1;
    nextHeartbeat_ = 0;
    wheelDelta_ = 0;
    dragging_ = false;
    events_.clear();
    return true;
}

void ViewerInput::set_ready(bool ready, Micros now)
{
    if (ready_ && !ready)
        clear(now);
    ready_ = ready;
}

void ViewerInput::wheel(Micros now, Point point, int delta)
{
    if (!epoch())
        return;
    constexpr int notch = 120; // WHEEL_DELTA
    wheelDelta_ += delta;
    const int steps = wheelDelta_ / notch;
    wheelDelta_ %= notch;
    if (steps)
        push(Action::wheel, now, point, static_cast<unsigned>(steps));
}

void ViewerInput::push(Action action, Micros now, Point point, unsigned code)
{
    if (!epoch() || (action == Action::up && !dragging_) || (action == Action::down && dragging_))
        return;
    if (events_.size() >= 128) {
        // A stalled UI must never leave a discarded key-up held on Host.
        clear(now);
        return;
    }
    Input event{action, epoch_, ++seq_, layout_, now, point, code};
    if (!valid(event))
        return;
    if (action == Action::down || action == Action::up)
        dragging_ = action == Action::down;
    if (!events_.empty() && events_.back().action == Action::move &&
        (action == Action::move || action == Action::down || action == Action::up))
        events_.pop_back();
    events_.push_back(event);
}

void ViewerInput::clear(Micros now)
{
    if (!epoch())
        return;
    wheelDelta_ = 0;
    // Drop unsent events in the old coordinate system, including queued
    // downs. A single ordered clear supersedes any pending releases.
    events_.clear();
    dragging_ = false;
    ++layout_;
    push(Action::clear, now);
}

std::vector<Input> ViewerInput::take(Micros now)
{
    if (!epoch())
        return {};
    if (now >= nextHeartbeat_) {
        push(Action::heartbeat, now);
        nextHeartbeat_ = now + heartbeat;
    }
    return std::exchange(events_, {});
}

void HostInput::grant(unsigned epoch, Micros now)
{
    revoke();
    view_.epoch = epoch;
    granted_ = now;
    view_.cursor = {canvas_width / 2, canvas_height / 2};
    layout_ = 1;
    deadline_ = now + lease;
}

void HostInput::release()
{
    keys_.reset();
    view_.dragging = false;
}

void HostInput::revoke()
{
    release();
    view_ = {};
    granted_ = deadline_ = 0;
}

void HostInput::close()
{
    // Sequence numbers persist across grants, but a new peer starts at 1.
    *this = {};
}

bool HostInput::apply(const Input& e, Micros now)
{
    if (!view_.epoch || e.epoch != view_.epoch || expired(now) || !valid(e) ||
        e.time < granted_ || e.time > now || now - e.time >= lease)
        return false;
    const auto action = e.action;
    if (action == Action::clear) {
        if (e.layout <= layout_ || e.seq <= control_)
            return false;
        release();
        layout_ = e.layout;
        position_ = std::max(position_, e.seq);
    } else if (e.layout != layout_) {
        return false;
    } else if (action == Action::move) {
        if (e.seq <= position_)
            return false;
        position_ = e.seq;
        view_.cursor = e.point;
        if (view_.dragging)
            view_.end = e.point;
        return true;
    } else if (e.seq <= control_) {
        return false;
    }
    if ((action == Action::down && view_.dragging) || (action == Action::up && !view_.dragging))
        return false;
    // Ordered actions carry their own coordinates. A later move can arrive
    // first, but can neither suppress that action nor rewind the cursor.
    control_ = e.seq;
    deadline_ = e.time + lease;
    if (action == Action::down || action == Action::up || action == Action::wheel) {
        if (e.seq > position_) {
            view_.cursor = e.point;
            position_ = e.seq;
        }
        if (action == Action::wheel) {
            view_.scroll = std::clamp(view_.scroll - 3 * static_cast<std::int32_t>(e.code), -10000, 10000);
        } else {
            view_.dragging = action == Action::down;
            if (view_.dragging) {
                ++view_.clicks;
                view_.anchor = e.point;
                view_.end = view_.cursor;
            } else {
                view_.end = e.point;
            }
        }
    } else if (action == Action::key_down || action == Action::key_up) {
        keys_.set(e.code, action == Action::key_down);
    } else if (action == Action::text) {
        auto& text = view_.text;
        if (e.code == 8) {
            if (!text.empty())
                text.pop_back();
        } else {
            if (text.size() == 20)
                text.erase(0, 1);
            text.push_back(static_cast<wchar_t>(e.code));
        }
    }
    if (action == Action::down || action == Action::text || action == Action::wheel)
        view_.response = e.seq;
    return true;
}
} // namespace flux
