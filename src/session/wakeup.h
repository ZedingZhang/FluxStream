#pragma once

#include "capture/timing.h"
#include <windows.h>
#include <winrt/base.h>
#include <algorithm>

namespace flux {

// A short millisecond timeout on the UI thread can round up to a whole
// scheduler tick. A per-session timer avoids changing the system timer period.
class Wakeup {
public:
    Wakeup() : timer_(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                            TIMER_MODIFY_STATE | SYNCHRONIZE))
    {
        if (!timer_)
            winrt::throw_last_error();
    }

    // Wake for input, a supplied GPU/WGC event, or the next polling deadline.
    bool wait(Micros delay, HANDLE event = nullptr)
    {
        LARGE_INTEGER due{};
        due.QuadPart = -10 * std::max<Micros>(1, delay);
        winrt::check_bool(SetWaitableTimer(timer_.get(), &due, 0, nullptr, nullptr, FALSE));
        const HANDLE events[]{event, timer_.get()};
        const auto state = MsgWaitForMultipleObjectsEx(event ? 2 : 1, events + (event ? 0 : 1),
                                                        INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (state == WAIT_FAILED)
            winrt::throw_last_error();
        return event && state == WAIT_OBJECT_0;
    }

private:
    winrt::handle timer_;
};

} // namespace flux
