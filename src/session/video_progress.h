#pragma once

#include "capture/timing.h"

namespace flux {

// A decoded surface is not necessarily a new picture. Pausing, or receiving
// while minimized, keeps the connection alive without confirming a resume.
struct VideoProgress {
    Micros last;
    bool resuming = false;

    void pause(Micros now)
    {
        last = now;
        resuming = true;
    }

    void observe(Micros now, bool presented, bool minimized = false)
    {
        if (presented || minimized)
            last = now;
        if (presented)
            resuming = false;
    }

    bool stalled(Micros now) const { return now - last > 3'000'000; }
};

} // namespace flux
