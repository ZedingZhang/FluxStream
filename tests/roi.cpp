#include "roi/policy.h"
#include "roi/load.h"
#include "roi/backend.h"
#include "session/video_progress.h"

#include <algorithm>
#include <cstdio>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (false)

using namespace flux::roi;

namespace {
Frame sample(unsigned id, flux::Micros time)
{
    return {id, time, {.valid = true}};
}

int age()
{
    Policy p;
    Policy slow;
    CHECK(slow.step(sample(1, 0), 0, false, {}, 2 * interval).start);
    CHECK(slow.step(sample(2, interval), interval, true, {}, 2 * interval).accepted);
    auto gap = slow.step(sample(3, lifetime + 1), lifetime + 1, false, {}, 2 * interval);
    CHECK(!gap.start && gap.reason == "expired");
    CHECK(slow.step(sample(4, 2 * interval), 2 * interval, false, {}, 2 * interval).start);
    auto first = p.step(sample(1, 100), 200, false);
    CHECK(first.start && !first.source && !first.accepted && p.pending());
    auto next = p.step(sample(2, 2000), 3000, true);
    CHECK(next.accepted && next.age == 2900 && next.source == 1 && !next.start);
    CHECK(!p.step(sample(3, 100100), 100199, false).start);
    CHECK(p.step(sample(4, 100200), 100200, false).start);
    CHECK(p.step(sample(5, 150100), 150100, false).age == lifetime);
    CHECK(p.step(sample(6, 150101), 150101, false).reason == "expired");
    auto blocked = p.step(sample(7, 300000), 300000, false);
    CHECK(!blocked.start && !blocked.source && p.pending());
    auto late = p.step(sample(8, 350200), 350200, true);
    CHECK(late.start && !late.accepted && late.reason == "expired" && !late.source);
    CHECK(p.step(sample(9, 380000), 380000, true).source == 8);
    return 0;
}

int fallback()
{
    CHECK(!valid_plan_size(1023) && valid_plan_size(1024));
    CHECK(valid_plan_size(64*1024*1024) && !valid_plan_size(64*1024*1024+1));
    LoadGate gate;
    gate.begin(100);
    CHECK(gate.loading() && !gate.ready());
    CHECK(gate.observe(99 + LoadGate::budget) == LoadGate::State::loading);
    CHECK(gate.observe(100 + LoadGate::budget) == LoadGate::State::timeout);
    CHECK(!gate.publish(true, 101 + LoadGate::budget) && !gate.ready());
    CHECK(gate.close() == LoadGate::State::timeout);
    gate.begin(102);
    CHECK(!gate.wait_for_video());
    CHECK(!gate.publish(true, 101) && !gate.ready() && !gate.loading());
    LoadGate slow;
    slow.begin(100);
    CHECK(!slow.publish(true, 100 + LoadGate::budget));
    CHECK(slow.observe(100 + LoadGate::budget) == LoadGate::State::timeout);
    LoadGate loaded;
    loaded.begin(100);
    CHECK(loaded.wait_for_video());
    CHECK(loaded.publish(true, 101));
    CHECK(loaded.observe(101 + LoadGate::budget) == LoadGate::State::ready);
    loaded.close();
    CHECK(!loaded.ready());
    LoadGate bad;
    bad.begin(100);
    CHECK(!bad.publish(false, 101) && bad.observe(102) == LoadGate::State::failed);
    CHECK(!bad.publish(true, 103) && !bad.ready());
    for (auto reason : {"missing", "plugin", "load", "disabled", "gpu_busy", "runtime", "reset"}) {
        Policy p;
        auto failure = p.step(sample(1, 100), 100, false, reason);
        CHECK(failure.reason == reason && !failure.start && !failure.source);
        CHECK(p.step(sample(2, 200), 200, false).start);
        CHECK(p.step(sample(3, 300), 300, false, reason).reason == reason);
        CHECK(p.pending());
        auto delayed = p.step(sample(4, 400), 400, true);
        CHECK(!delayed.source && !delayed.accepted && !p.pending());
        CHECK(p.step(sample(5, 101000), 101000, false).start);
        CHECK(p.step(sample(6, 102000), 102000, true).source == 5);
        CHECK(!p.step(sample(7, 103000), 103000, false, reason).source);
        CHECK(!p.step(sample(8, 104000), 104000, false).source);
    }
    Policy p;
    CHECK(!p.step(sample(1, 400), 399, false).start);
    CHECK(!p.step(sample(2, 0), 200000, false).start);
    CHECK(p.step(sample(3, 200000), 200000, false).start);
    auto frame = sample(4, 210000);
    frame.view.valid = false;
    CHECK(p.step(frame, 210000, true).reason == "no_signature");
    return 0;
}

int reset()
{
    flux::VideoProgress progress{100};
    progress.pause(200);
    progress.observe(201, false);
    CHECK(progress.resuming && progress.last == 200);
    progress.observe(3'000'201, false);
    CHECK(progress.stalled(3'000'201));
    progress.observe(3'000'202, false, true);
    CHECK(progress.resuming && !progress.stalled(3'000'203));
    progress.observe(3'000'204, true);
    CHECK(!progress.resuming && progress.last == 3'000'204);
    for (unsigned test = 0; test < 6; ++test) {
        Policy p;
        CHECK(p.step(sample(2, 100), 100, false).start);
        CHECK(p.step(sample(3, 5000), 5000, true).source == 2);
        CHECK(p.step(sample(4, 101000), 101000, false).start);
        auto frame = sample(5, 102000);
        switch (test) {
        case 0: frame.w = 1280; frame.h = 720; break;
        case 1: ++frame.view.layout; break;
        case 2: frame.revision += 2; break; // off and on before the next encode
        case 3: std::fill_n(frame.view.luma.begin(), 29, std::uint8_t{17}); break;
        case 4: frame.id = 1; break;
        case 5: frame.sampled = 0; break;
        }
        auto invalid = p.step(frame, 102000, false);
        CHECK(!invalid.source && !invalid.start && p.pending());
        auto late = p.step(sample(6, 104000), 104000, true);
        CHECK(!late.accepted && !late.source && !p.pending());
    }
    View a{}, b{};
    b.luma.fill(16);
    CHECK(!moved(a, b));
    std::fill_n(b.luma.begin(), 28, std::uint8_t{17});
    CHECK(!moved(a, b));
    b.luma[28] = 17;
    CHECK(moved(a, b) && moved(b, a));
    return 0;
}
} // namespace

int main(int argc, char** argv)
{
    if (argc != 2)
        return 2;
    std::string_view test = argv[1];
    if (test == "roi_age") return age();
    if (test == "ai_fallback") return fallback();
    if (test == "device_reset") return reset();
    return 2;
}
