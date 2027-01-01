#include "session/render_recovery.h"

#include <cstdio>
#include <initializer_list>
#include <string_view>

using namespace flux;

#define REQUIRE(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d failed: %s\n", __LINE__, #expr); return 1; } } while (false)

static std::string_view failure(auto operation)
{
    try {
        operation();
        return {};
    } catch (const RenderFailure& e) {
        return e.reason;
    }
}

int main()
{
    using enum RenderResult;
    REQUIRE(render_error(true, true) == device_lost);
    REQUIRE(render_error(false, true) == device_lost);
    REQUIRE(render_error(true, false) == target_lost);
    REQUIRE(render_error(false, false) == failed);

    RenderRecovery live;
    unsigned draws = 0, rebuilds = 0;
    auto redraw = [&](bool rebuild) {
        ++draws;
        rebuilds += rebuild;
        return rebuild ? drawn : target_lost;
    };
    REQUIRE(!live.render([](bool) { return drawn; }));
    REQUIRE(live.render(redraw));
    REQUIRE(draws == 2 && rebuilds == 1);
    REQUIRE(!live.render([](bool) { return drawn; }));
    REQUIRE(failure([&] { live.render(redraw); }) == "render_target_lost");
    REQUIRE(draws == 3 && rebuilds == 1);
    // An already-queued WM_PAINT must not initiate another draw.
    REQUIRE(failure([&] { live.render(redraw); }) == "render_target_lost");
    REQUIRE(draws == 3 && rebuilds == 1);

    for (auto result : {target_lost, device_lost, failed}) {
        RenderRecovery persistent;
        draws = rebuilds = 0;
        auto fault = [&](bool rebuild) {
            ++draws;
            rebuilds += rebuild;
            return result;
        };
        const auto reason = result == device_lost ? "device_lost" : "render_target_lost";
        REQUIRE(failure([&] { persistent.render(fault); }) == reason);
        REQUIRE(failure([&] { persistent.render(fault); }) == reason);
        REQUIRE(draws == (result == target_lost ? 2u : 1u));
        REQUIRE(rebuilds == (result == target_lost ? 1u : 0u));

        RenderRecovery lostDuringRebuild;
        draws = 0;
        REQUIRE(failure([&] {
            lostDuringRebuild.render([&](bool rebuild) {
                ++draws;
                return rebuild ? result : target_lost;
            });
        }) == reason);
        REQUIRE(draws == 2);
    }
    return 0;
}
