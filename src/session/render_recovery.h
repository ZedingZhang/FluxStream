#pragma once

#include <stdexcept>

namespace flux {

struct RenderFailure final : std::runtime_error {
    explicit RenderFailure(const char* code) : std::runtime_error(code), reason(code) {}
    const char* const reason;
};

enum class RenderResult { drawn, target_lost, device_lost, failed };

// EndDraw can request a new target even when the underlying GPU has hung.
constexpr RenderResult render_error(bool recreateTarget, bool deviceLost) noexcept
{
    if (deviceLost)
        return RenderResult::device_lost;
    return recreateTarget ? RenderResult::target_lost : RenderResult::failed;
}

// One rebuild per renderer. Only drawing is repeated, so capture, frame
// selection, input processing and Present stay outside the retry.
class RenderRecovery {
public:
    template<class Draw>
    bool render(Draw draw)
    {
        if (failure_)
            throw RenderFailure(failure_);
        auto result = draw(false);
        if (result == RenderResult::drawn)
            return false;
        if (result == RenderResult::target_lost && !rebuilt_) {
            rebuilt_ = true;
            result = draw(true);
            if (result == RenderResult::drawn)
                return true;
        }
        failure_ = result == RenderResult::device_lost ? "device_lost" : "render_target_lost";
        throw RenderFailure(failure_);
    }

private:
    bool rebuilt_ = false;
    const char* failure_ = nullptr;
};

} // namespace flux
