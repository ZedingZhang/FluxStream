#include "roi/stream.h"
#include "session/startup.h"

#include <algorithm>
#include <cstdio>
#include <fstream>

using namespace flux;
using namespace flux::roi;

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (false)

int main()
{
    for (auto winner : {LoadGate::State::ready, LoadGate::State::timeout, LoadGate::State::closed}) {
        LoadGate gate;
        gate.begin(100);
        unsigned released = 0;
        {
            LoadedModel candidate;
            candidate.backend.context = &released;
            candidate.backend.close = [](void* p) noexcept { ++*static_cast<unsigned*>(p); };
            if (winner == LoadGate::State::closed)
                gate.close();
            const bool onTime = winner == LoadGate::State::ready;
            const auto finish = onTime ? 101 : 100 + LoadGate::budget;
            CHECK(candidate.publish(gate, true, finish) == onTime);
            CHECK(gate.observe(finish) == winner);
            CHECK(released == unsigned(!onTime));
            CHECK(bool(candidate.backend.context) == onTime);
            gate.close();
            candidate.reset();
        }
        CHECK(released == 1);
    }

    const std::filesystem::path dir = "loader-test";
    std::filesystem::create_directories(dir);
    CHECK(SetEnvironmentVariableW(L"FLUXSTREAM_RECOVERY_TEST", L"model_timeout"));
    CHECK(!startup::test("model_timeout")); // No lab output directory yet.
    startup::open(dir, true, now_us());
    CHECK(startup::test("model_timeout"));

    const auto plan = dir / "sample.plan";
    std::ofstream(plan) << "truncated";
    for (const auto& path : {dir / "absent.plan", plan}) {
        Stream stream;
        stream.configure(path, {}, Mode::apply);
        stream.prepare_loader(nullptr, path);
        CHECK(stream.status() == Status::loading && stream.pending() && stream.failure().empty());
        CHECK(stream.select(nullptr, {1, now_us(), {}}).size() == blocks);
        stream.video_started();
        const auto deadline = now_us() + 2'000'000;
        while (stream.pending() && now_us() < deadline)
            std::this_thread::yield();
        CHECK(!stream.sampling() && stream.qp_map_enabled() && !stream.pending());
        const auto map = stream.select(nullptr, {2, now_us(), {}});
        CHECK(map.size() == blocks && std::all_of(map.begin(), map.end(), [](auto v) { return v == 0; }));
        CHECK(stream.failure() == (path == plan ? "load" : "missing"));
        CHECK(stream.status() == Status::unavailable && !stream.selected());
    }

    // The worker waits for cancellation without touching CUDA or a device.
    // Close both immediately and after the codec has consumed plain frames.
    std::ofstream(plan) << std::string(1024, '0');
    {
        Stream stream;
        stream.configure(plan, {}, Mode::apply);
        stream.prepare_loader(nullptr, plan);
        stream.cancel_before_video();
        stream.video_started();
        CHECK(stream.failure() == "canvas_context" && stream.status() == Status::unavailable);
        auto map = stream.select(nullptr, {1, now_us(), {.valid = true}});
        CHECK(map.size() == blocks && std::all_of(map.begin(), map.end(), [](auto v) { return v == 0; }));
        stream.close();
        CHECK(!stream.pending() && !stream.sampling());
    }
    for (unsigned frames : {0u, 3u}) {
        Stream stream;
        stream.configure(plan, {}, Mode::apply);
        stream.prepare_loader(nullptr, plan);
        CHECK(stream.pending() && !stream.sampling());
        for (unsigned i = 0; i < frames; ++i) {
            auto map = stream.select(nullptr, {i + 1, now_us(), {.valid = true}});
            CHECK(map.size() == blocks && std::all_of(map.begin(), map.end(), [](auto v) { return v == 0; }));
            CHECK(!stream.selected() && stream.status() == Status::loading);
            if (!i)
                stream.video_started();
        }
        stream.close();
        stream.close();
        CHECK(!stream.pending() && !stream.sampling() && !stream.selected() && !stream.qp_map_enabled());
        CHECK(stream.status() == Status::absent && stream.select(nullptr, {4, now_us(), {}}).empty());
    }
    return 0;
}
