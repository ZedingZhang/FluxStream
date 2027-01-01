#pragma once

#include "capture/timing.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

namespace flux::roi {

constexpr unsigned width = 1920, height = 1080;
constexpr unsigned columns = 120, rows = 68, blocks = columns * rows;
constexpr unsigned budget = 1200;
constexpr int delta = -5;
constexpr float threshold = 0.90f;
constexpr Micros interval = 100'000, lifetime = 150'000;
enum class Status { absent, loading, on, off, fallback, observing, unavailable };
enum class Mode { apply, observe, test, half_rate };
using Map = std::array<std::int8_t, blocks>;

struct View {
    unsigned layout = 0;
    std::array<std::uint8_t, 32 * 18> luma{};
    bool valid = false;
    bool unavailable = false;
};

struct Frame {
    unsigned id;
    Micros sampled;
    View view;
    unsigned revision = 0; // local AI enable/disable and pause transitions
    unsigned w = width, h = height;
};

inline bool moved(const View& a, const View& b)
{
    unsigned changed = 0;
    for (unsigned i = 0; i < a.luma.size(); ++i) {
        const int diff = int(a.luma[i]) - b.luma[i];
        changed += diff > 16 || diff < -16;
    }
    // The validation scroll sweep in ml.motion rejected every fast-scroll
    // reuse at 5%. A static or slowly changing canvas can still reuse a map.
    return changed * 100 > a.luma.size() * 5;
}

struct Decision {
    std::string_view reason;
    bool start = false, accepted = false;
    unsigned source = 0;
    Micros age = 0;
};

// Codec queue only. Invalidating a job never frees its slot. Only an observed
// completion can do that, even after a layout change or a local off/on cycle.
class Policy {
public:
    bool pending() const { return pending_.has_value(); }

    Decision step(const Frame& frame, Micros now, bool done, std::string_view bypass = {},
                  Micros cadence = interval)
    {
        if (frame.w != width || frame.h != height)
            bypass = "size";
        if (bypass.empty() && (!frame.view.valid || frame.sampled > now))
            bypass = "no_signature";
        const auto invalid = [&](const Frame& sample) -> std::string_view {
            if (!bypass.empty())
                return bypass;
            if (sample.revision != frame.revision || sample.view.layout != frame.view.layout ||
                frame.id < sample.id || frame.sampled < sample.sampled)
                return "layout";
            if (now - sample.sampled > lifetime)
                return "expired";
            if (moved(sample.view, frame.view))
                return "motion";
            return {};
        };
        Decision result{bypass};
        if (pending_ && rejected_.empty())
            rejected_ = invalid(*pending_);
        if (ready_) {
            if (auto reason = invalid(*ready_); !reason.empty()) {
                result.reason = reason;
                ready_.reset();
            }
        }
        if (pending_ && done) {
            if (rejected_.empty()) {
                ready_ = *pending_;
                result.accepted = true;
            } else if (result.reason.empty()) {
                result.reason = rejected_;
            }
            pending_.reset();
            rejected_ = {};
        }
        if (!bypass.empty())
            return result;
        if (ready_) {
            result.reason = "applied";
            result.source = ready_->id;
            result.age = now - ready_->sampled;
        } else if (result.reason.empty()) {
            result.reason = !rejected_.empty() ? rejected_ : pending_ ? "pending" : "warming";
        }
        if (!pending_ && now >= next_ && now - frame.sampled <= lifetime) {
            pending_ = frame;
            next_ = now + cadence;
            result.start = true;
        }
        return result;
    }

private:
    std::optional<Frame> pending_, ready_;
    std::string_view rejected_;
    Micros next_ = 0;
};

} // namespace flux::roi
