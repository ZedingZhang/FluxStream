#include "video/slots.h"

#include <cstdio>

using flux::EncoderSlots;

#define REQUIRE(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d failed: %s\n", __LINE__, #expr); return 1; } } while (false)

static bool rejected(auto operation)
{
    try {
        operation();
        return false;
    } catch (const std::logic_error&) {
        return true;
    }
}

static int submission_tests()
{
    enum Status { busy, accepted, rejected_frame };
    unsigned attempts = 0, waits = 0;
    EncoderSlots slots(true);
    slots.copied(0);
    slots.submitted(0);
    slots.copied(1);
    // Older frames may complete during backoff. The current slot stays owned.
    bool retained = true;
    const auto status = flux::retry_busy(busy, [&] { return ++attempts < 3 ? busy : accepted; }, [&] {
        if (++waits == 1)
            slots.completed(0);
        retained &= !slots.available() && !slots.pending();
    });
    REQUIRE(status == accepted && attempts == 3 && waits == 2 && retained);
    slots.submitted(1);
    REQUIRE(slots.close() && slots.closed() && !slots.close());
    REQUIRE(!slots.available() && rejected([&] { slots.copied(2); }));
    slots.completed(1);
    slots.release(0);
    slots.release(1);
    REQUIRE(!slots.available() && slots.empty());

    attempts = waits = 0;
    REQUIRE(flux::retry_busy(busy, [&] { ++attempts; return busy; }, [&] { ++waits; }) == busy);
    REQUIRE(attempts == 5 && waits == 4);
    attempts = waits = 0;
    REQUIRE(flux::retry_busy(busy, [&] { ++attempts; return rejected_frame; }, [&] { ++waits; }) == rejected_frame);
    REQUIRE(attempts == 1 && !waits);
    return 0;
}

int main()
{
    REQUIRE(submission_tests() == 0);
    EncoderSlots slots(true);
    REQUIRE(slots.empty() && slots.count == 4);
    REQUIRE(rejected([&] { slots.submitted(0); }));
    REQUIRE(rejected([&] { slots.copied(4); }));
    for (unsigned i = 0; i < slots.count; ++i) {
        REQUIRE(slots.available() == i);
        slots.copied(i);
        REQUIRE(!slots.available() && !slots.empty());
        REQUIRE(rejected([&] { slots.completed(i); }));
        slots.submitted(i);
        REQUIRE(rejected([&] { slots.release(i); }));
    }
    REQUIRE(!slots.available() && !slots.ready() && slots.pending() == 0u);
    REQUIRE(rejected([&] { slots.completed(1); }));
    for (unsigned i = 0; i < slots.count; ++i)
        slots.completed(i);
    REQUIRE(!slots.pending() && !slots.available());
    REQUIRE(rejected([&] { slots.copied(0); }));
    REQUIRE(rejected([&] { slots.release(1); }));
    for (unsigned n = 0; n < 17; ++n) {
        const auto i = n % slots.count;
        REQUIRE(slots.ready() == i);
        slots.release(i);
        REQUIRE(rejected([&] { slots.release(i); }));
        REQUIRE(slots.available() == i);
        slots.copied(i);
        slots.submitted(i);
        REQUIRE(slots.pending() == i && !slots.available());
        slots.completed(i);
    }
    for (unsigned n = 0; n < slots.count; ++n)
        slots.release((n + 1) % slots.count);
    REQUIRE(slots.empty() && !slots.pending() && !slots.ready());

    EncoderSlots serial(false);
    serial.copied(0);
    serial.submitted(0);
    REQUIRE(!serial.available());
    serial.completed(0);
    REQUIRE(!serial.available());
    serial.release(0);
    REQUIRE(serial.available() == 0u && serial.empty());
    return 0;
}
