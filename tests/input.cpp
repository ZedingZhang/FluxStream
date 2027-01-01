#include "session/input.h"
#include "capture/frame_id.h"

#include <array>
#include <cstdio>
#include <stdexcept>
#include <string_view>

using namespace flux;

#define REQUIRE(...) do { if (!(__VA_ARGS__)) throw std::runtime_error(#__VA_ARGS__); } while (false)

namespace {
constexpr Micros t = 12'345'678'901;
constexpr Input click{Action::down, 7, 10, 1, t, {101, 202}};

void input()
{
    std::array<std::uint8_t, 32> bytes{};
    encode_input(click, bytes);
    REQUIRE(bytes[8] == 10 && bytes[16] == 101 && bytes[18] == 202);
    REQUIRE(decode_input(bytes, false) == click);
    REQUIRE(!decode_input(bytes, true));
    for (unsigned index : {0, 2, 3, 17, 19, 20, 31}) {
        auto broken = bytes;
        broken[index] = 255;
        REQUIRE(!decode_input(broken, false));
    }
    const Input grant{Action::grant, 7, 0, 0, t};
    encode_input(grant, bytes);
    REQUIRE(decode_input(bytes, false) == grant);
    HostInput host;
    REQUIRE(!host.apply(click, t));
    host.grant(7, t);
    REQUIRE(host.apply(click, t));
    REQUIRE(host.view().dragging && host.view().response == click.seq);
    REQUIRE(host.apply({Action::move, 7, 11, 1, t, {400, 400}}, t));
    REQUIRE(host.view().anchor == click.point && host.view().end == Point{400, 400});
    REQUIRE(host.apply({Action::up, 7, 12, 1, t, {500, 501}}, t));
    REQUIRE(!host.view().dragging && host.view().response == click.seq);
    REQUIRE(host.view().end == Point{500, 501});
    REQUIRE(host.apply({Action::text, 7, 13, 1, t, {}, L'中'}, t));
    REQUIRE(host.view().text == L"中" && host.view().response == 13);
    REQUIRE(host.apply({Action::text, 7, 14, 1, t, {}, 8}, t));
    REQUIRE(host.view().text.empty());
    REQUIRE(host.apply({Action::wheel, 7, 15, 1, t, {5, 80}, 1}, t));
    REQUIRE(host.view().scroll == -3 && host.view().response == 15);
    const auto marker = encode_marker(host.view().response, 7);
    REQUIRE(decode_marker(marker)->frame == 15 && !decode_marker(marker ^ 1));

    ViewerInput viewer;
    viewer.open(t);
    viewer.push(Action::down, t, click.point);
    REQUIRE(viewer.take(t).empty());
    REQUIRE(viewer.authorize(grant, t));
    viewer.push(Action::down, t, click.point);
    viewer.push(Action::text, t, {}, 'x');
    REQUIRE(viewer.take(t).empty() && !viewer.epoch() && !viewer.dragging());
    viewer.set_ready(true, t);
    for (unsigned x = 0; x < 1000; ++x)
        viewer.push(Action::move, t, {x, 150});
    const auto batch = viewer.take(t);
    REQUIRE(batch.size() == 2 && batch[0].action == Action::move && batch[0].point.x == 999);
    encode_input(batch[0], bytes);
    REQUIRE(decode_input(bytes, true) == batch[0] && !decode_input(bytes, false));
    viewer.push(Action::move, t, {888, 100});
    viewer.push(Action::down, t, {444, 200});
    const auto down = viewer.take(t);
    REQUIRE(down.size() == 1 && down[0].point == Point{444, 200});
    REQUIRE(viewer.authorize({Action::grant, 8, 0, 0, t}, t));
    REQUIRE(!viewer.dragging());
    viewer.take(t);
    viewer.wheel(t, {}, 40);
    viewer.wheel(t, {}, 30);
    REQUIRE(viewer.take(t).empty());
    viewer.wheel(t, {}, 50);
    viewer.wheel(t, {}, -240);
    const auto steps = viewer.take(t);
    REQUIRE(steps.size() == 2 && steps[0].code == 1 && static_cast<int>(steps[1].code) == -2);
    for (int i = 0; i < 2; ++i) {
        viewer.push(Action::down, t, click.point);
        viewer.push(Action::up, t, click.point);
    }
    HostInput doubleClick;
    doubleClick.grant(8, t);
    for (const auto& e : viewer.take(t))
        REQUIRE(doubleClick.apply(e, t));
    REQUIRE(doubleClick.view().clicks == 2 && !doubleClick.view().dragging);
}

void coordinate()
{
    const auto wide = fit_video(1200, 680);
    REQUIRE(!wide.map(119, 100, 96) && !wide.map(1080, 100, 96));
    REQUIRE(wide.map(120, 60, 96) == Point{0, 0});
    REQUIRE(wide.map(1079, 599, 96) == Point{1918, 1078});
    REQUIRE(wide.map(900, 495, 144) == Point{960, 540});
    REQUIRE(wide.map(180, 90, 144) == Point{0, 0});
    REQUIRE(!wide.map(179, 90, 144) && !wide.map(180, 900, 144));
    const auto tall = fit_video(960, 800);
    REQUIRE(!tall.map(320, 119, 96) && !tall.map(320, 660, 96));
    REQUIRE(tall.map(480, 390, 96) == Point{960, 540});
    REQUIRE(!tall.map(-1, 230, 96) && !tall.map(10, 200, 0));
    REQUIRE(!fit_video(0, 0).map(0, 0, 96));
    REQUIRE(fit_video(1920, 1220).map(1919, 1139, 96) == Point{1919, 1079});
    for (const auto rect : {wide, tall}) {
        const int x = static_cast<int>(rect.left), y = static_cast<int>(rect.top);
        REQUIRE(rect.map(x, y, 96) == Point{0, 0});
        REQUIRE(rect.map(x + 959, y, 96) == Point{1918, 0});
        REQUIRE(rect.map(x, y + 539, 96) == Point{0, 1078});
        REQUIRE(rect.map(x + 959, y + 539, 96) == Point{1918, 1078});
    }
}

void focus()
{
    ViewerInput viewer;
    HostInput host;
    host.grant(7, t);
    viewer.open(t);
    REQUIRE(viewer.authorize({Action::grant, 7, 0, 0, t}, t));
    viewer.set_ready(true, t);
    viewer.push(Action::key_down, t, {}, 16);
    viewer.push(Action::down, t, click.point);
    const auto held = viewer.take(t);
    for (const auto& event : held)
        REQUIRE(host.apply(event, t));
    REQUIRE(host.keys() == 1 && host.view().dragging);
    viewer.clear(t + 1);
    const auto released = viewer.take(t + 1);
    REQUIRE(released.size() == 1 && released.front().action == Action::clear);
    REQUIRE(host.apply(released[0], t + 1));
    REQUIRE(!host.keys() && !host.view().dragging && !viewer.dragging());
    REQUIRE(!host.apply({Action::key_down, 7, 20, 1, t, {}, 16}, t + 1));
    viewer.push(Action::down, t + 2, click.point);
    viewer.push(Action::key_down, t + 2, {}, 16);
    for (const auto& event : viewer.take(t + 2))
        REQUIRE(host.apply(event, t + 2));
    REQUIRE(host.keys() && host.view().dragging);
    REQUIRE(host.expired(t + 1'500'002));
    REQUIRE(!host.apply({Action::heartbeat, 7, 100, 2, t + 1'500'002}, t + 1'500'002));
    host.revoke();
    REQUIRE(!host.keys() && !host.view().dragging && !host.view().epoch);
    viewer.push(Action::down, t + 3, click.point);
    viewer.push(Action::text, t + 3, {}, 'z');
    viewer.clear(t + 4);
    viewer.clear(t + 5);
    const auto cleared = viewer.take(t + 5);
    REQUIRE(cleared.size() == 1 && cleared[0].action == Action::clear);
    REQUIRE(viewer.authorize({Action::revoke, 7, 0, 0, t + 6}, t + 6));
    REQUIRE(viewer.take(t + 2'000'000).empty());
}

void reconnect()
{
    ViewerInput viewer;
    HostInput host;
    const Input grant{Action::grant, 1, 0, 0, t};
    viewer.open(t);
    viewer.set_ready(true, t);
    host.grant(1, t);
    REQUIRE(viewer.authorize(grant, t));
    viewer.push(Action::key_down, t, {}, 16);
    viewer.push(Action::down, t, click.point);
    viewer.push(Action::text, t, {}, 'x');
    const auto old = viewer.take(t);
    for (const auto& event : old)
        REQUIRE(host.apply(event, t));
    viewer.push(Action::move, t, {10, 20});
    REQUIRE(viewer.pending() == 1 && viewer.dragging());
    REQUIRE(host.keys() == 1 && host.view().dragging && host.view().text == L"x");

    viewer.close();
    host.close();
    REQUIRE(!viewer.authorized() && !viewer.dragging() && !viewer.pending());
    REQUIRE(!viewer.authorize(grant, t) && viewer.take(t).empty());
    REQUIRE(!host.keys() && !host.view().dragging && !host.view().epoch);
    REQUIRE(!host.view().response && !host.view().clicks && host.view().text.empty());

    // Reopen immediately, while the old input would still be within the lease.
    viewer.open(t + 1);
    REQUIRE(!viewer.authorize(grant, t + 1));
    REQUIRE(!viewer.authorize({Action::grant, 9, 0, 0, t + 2}, t + 1));
    for (const auto& event : old)
        REQUIRE(!host.apply(event, t + 1));
    host.grant(1, t + 2);
    const Input fresh{Action::grant, 1, 0, 0, t + 2};
    REQUIRE(viewer.authorize(fresh, t + 2));
    REQUIRE(!viewer.authorize({Action::revoke, 1, 0, 0, t}, t + 2));
    REQUIRE(!viewer.authorize({Action::grant, 9, 0, 0, t}, t + 2));
    for (const auto& event : old)
        REQUIRE(!host.apply(event, t + 2));
    viewer.push(Action::down, t + 2, click.point);
    REQUIRE(!viewer.epoch() && !viewer.pending()); // No live frame in this session yet.
    viewer.set_ready(true, t + 3);
    viewer.push(Action::down, t + 3, {501, 502});
    const auto events = viewer.take(t + 3);
    REQUIRE(events.size() == 2 && events[0].seq == 1 && events[1].action == Action::heartbeat);
    for (const auto& event : events)
        REQUIRE(host.apply(event, t + 3));
    REQUIRE(host.view().anchor == Point{501, 502} && !host.keys());
    REQUIRE(viewer.authorize({Action::revoke, 1, 0, 0, t + 4}, t + 4));
    REQUIRE(!viewer.authorize({Action::grant, 1, 0, 0, t + 5}, t + 5));
    REQUIRE(!viewer.authorize({Action::grant, 2, 0, 0, t + 5}, t + 1'500'005));
    REQUIRE(!viewer.authorized() && !viewer.dragging());
}

void stale_event()
{
    reconnect();
    HostInput host;
    host.grant(7, t);
    REQUIRE(!host.apply({Action::down, 6, 1, 1, t}, t));
    REQUIRE(!host.apply({Action::down, 7, 1, 2, t}, t));
    REQUIRE(!host.apply({Action::down, 7, 1, 1, t - 1}, t));
    REQUIRE(!host.apply({Action::down, 7, 1, 1, t - 1'500'000}, t));
    REQUIRE(!host.apply({Action::down, 7, 1, 1, t + 1}, t));
    const Input ahead{Action::move, 7, 15, 1, t, {801, 801}};
    REQUIRE(host.apply(ahead, t));
    REQUIRE(host.apply(click, t));
    REQUIRE(host.view().anchor == click.point && host.view().cursor == ahead.point);
    REQUIRE(host.view().end == ahead.point && !host.apply(click, t));
    REQUIRE(host.apply({Action::up, 7, 16, 1, t, {405, 220}}, t));
    REQUIRE(!host.apply(ahead, t) && !host.apply(click, t));
    REQUIRE(host.view().cursor == Point{405, 220} && host.view().clicks == 1);
    REQUIRE(host.apply({Action::clear, 7, 19, 2, t}, t));
    REQUIRE(!host.apply({Action::move, 7, 20, 1, t}, t));
    host.revoke();
    REQUIRE(!host.apply({Action::down, 7, 21, 2, t}, t));
    host.grant(8, t);
    REQUIRE(!host.apply({Action::down, 7, 22, 1, t}, t));
    REQUIRE(host.apply({Action::down, 8, 23, 1, t}, t));
}
} // namespace

int main(int argc, char** argv)
{
    if (argc != 2)
        return 2;
    try {
        const std::string_view test = argv[1];
        if (test == "input") input();
        else if (test == "coordinate") coordinate();
        else if (test == "focus") focus();
        else if (test == "stale_event") stale_event();
        else return 2;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
