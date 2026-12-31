#include "session/timeline.h"

#include <cstdio>

using namespace flux;

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d failed: %s\n", __LINE__, #expr); return 1; } } while (false)

int main()
{
    CHECK(ticks_to_us(123'456'789'012'345, 10'000'000) == 12'345'678'901'234);
    CHECK(ticks_to_us(3'579'545, 3'579'545) == 1'000'000);
    const auto start = now_us();
    CHECK(start > 0 && now_us() >= start);

    Message sent{};
    sent.kind = Kind::video;
    sent.session = 99;
    sent.frame = 42;
    sent.content = 12;
    sent.width = 1280;
    sent.height = 720;
    sent.source_us = 12'345'678'901'234;
    sent.capture_us = sent.source_us + 3;
    sent.media_us = sent.capture_us + 2'000'000;
    sent.idr = sent.replay = true;
    sent.payload = {1};
    const auto received = wire::decode(wire::encode(sent));
    validate_timeline(received, sent.media_us);
    CHECK(received.source_us == sent.source_us && received.capture_us == sent.capture_us);
    CHECK(received.media_us == sent.media_us && received.replay);
    const auto invalid = [&](Message changed) {
        try { validate_timeline(changed, sent.media_us + 1); }
        catch (const ProtocolError&) { return true; }
        return false;
    };
    auto bad = received;
    bad.idr = false;
    CHECK(invalid(bad));
    bad = received;
    bad.source_us = sent.capture_us + 1;
    CHECK(invalid(bad));
    bad = received;
    bad.media_us = sent.capture_us - 1;
    CHECK(invalid(bad));
    bad.media_us = sent.media_us + 2;
    CHECK(invalid(bad));
    return 0;
}
