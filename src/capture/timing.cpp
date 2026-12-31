#include "timing.h"

#include <windows.h>
#include <winrt/base.h>

namespace flux {

Micros now_us()
{
    static const auto frequency = [] {
        LARGE_INTEGER f{};
        winrt::check_bool(QueryPerformanceFrequency(&f));
        return f.QuadPart;
    }();
    LARGE_INTEGER t{};
    winrt::check_bool(QueryPerformanceCounter(&t));
    return ticks_to_us(t.QuadPart, frequency);
}

} // namespace flux
