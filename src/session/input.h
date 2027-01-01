#pragma once

#include "capture/timing.h"

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace flux {

constexpr unsigned canvas_width = 1920, canvas_height = 1080;

struct Point {
    unsigned x = 0, y = 0;
    bool operator==(const Point&) const = default;
};

// Geometry in DIPs, shared by painting and mouse hit testing.
struct VideoRect {
    static constexpr int header = 60, footer = 80;
    float left, top, right, bottom;
    std::optional<Point> map(int x, int y, unsigned dpi) const;
};
VideoRect fit_video(float width, float height);

enum class Action : std::uint8_t {
    grant, revoke, heartbeat, clear, down, up, move, wheel, key_down, key_up, text
};

struct Input {
    Action action;
    unsigned epoch, seq, layout;
    Micros time;
    Point point{};
    unsigned code = 0;
    bool operator==(const Input&) const = default;
};

void encode_input(const Input& input, std::span<std::uint8_t, 32> bytes);
std::optional<Input> decode_input(std::span<const std::uint8_t, 32> bytes, bool motion);

// Viewer events get their sequence and timestamp at the window, before sending.
// A grant changes the epoch. Sequence numbers persist for the whole connection.
class ViewerInput {
public:
    void open(Micros now);
    void close();
    bool authorize(const Input& event, Micros now);
    void set_ready(bool ready, Micros now);
    void wheel(Micros now, Point point, int delta);
    void push(Action action, Micros now, Point point = {}, unsigned code = 0);
    void clear(Micros now);
    std::vector<Input> take(Micros now);
    unsigned epoch() const { return ready_ ? epoch_ : 0; }
    bool authorized() const { return epoch_ != 0; }
    bool dragging() const { return dragging_; }
    std::size_t pending() const { return events_.size(); }

private:
    unsigned epoch_ = 0, lastEpoch_ = 0, seq_ = 0, layout_ = 1;
    bool dragging_ = false, ready_ = false;
    int wheelDelta_ = 0;
    Micros permissionSince_ = 0, nextHeartbeat_ = 0;
    std::vector<Input> events_;
};

// A copy of this small model is all the source thread needs to draw the canvas.
struct CanvasInput {
    unsigned epoch = 0, response = 0, clicks = 0;
    Point cursor{}, anchor{}, end{};
    bool dragging = false;
    int scroll = 0;
    std::wstring text;
};

class HostInput {
public:
    void grant(unsigned epoch, Micros now);
    void revoke();
    void close();
    bool apply(const Input& event, Micros now);
    bool expired(Micros now) const { return view_.epoch && now >= deadline_; }
    const CanvasInput& view() const { return view_; }
    unsigned keys() const { return static_cast<unsigned>(keys_.count()); }

private:
    void release();
    CanvasInput view_;
    std::bitset<256> keys_;
    unsigned layout_ = 1, control_ = 0, position_ = 0;
    Micros granted_ = 0, deadline_ = 0;
};

} // namespace flux
