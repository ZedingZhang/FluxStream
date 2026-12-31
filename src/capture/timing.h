#pragma once

#include <cstdint>
#include <stdexcept>

namespace flux {

using Micros = std::int64_t;
Micros now_us();

// Split first: multiplying a machine-uptime tick count by 1,000,000 can overflow.
constexpr Micros ticks_to_us(std::int64_t ticks, std::int64_t frequency)
{
    if (frequency <= 0)
        throw std::invalid_argument("Invalid QPC frequency");
    return (ticks / frequency) * 1'000'000 + (ticks % frequency) * 1'000'000 / frequency;
}

class Cadence {
public:
    Cadence(Micros start, unsigned fps) : start_(start), fps_(fps)
    {
        if (fps == 0 || fps > 1'000'000)
            throw std::invalid_argument("Invalid frame rate");
    }

    // Use absolute target slots. If late, draw just one frame and skip missed slots.
    bool due(Micros now)
    {
        if (now < deadline())
            return false;
        next_ = (now - start_) * fps_ / 1'000'000 + 1;
        return true;
    }

    Micros deadline() const { return start_ + (next_ * 1'000'000 + fps_ - 1) / fps_; }

private:
    Micros start_;
    Micros next_ = 0;
    unsigned fps_;
};

} // namespace flux
