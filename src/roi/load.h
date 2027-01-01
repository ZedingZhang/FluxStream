#pragma once

#include "capture/timing.h"

#include <atomic>

namespace flux::roi {

// Publishing the optional worker is a one-shot decision. The codec never
// waits for it. If a slow loader loses to timeout or close, it cannot revive AI.
class LoadGate {
public:
    enum class State { idle, loading, ready, failed, timeout, closed };
    static constexpr Micros budget = 5'000'000;

    // The codec is the only starter. Close runs after codec callbacks drain.
    void begin(Micros now)
    {
        if (state_ != State::idle)
            return;
        deadline_ = now + budget;
        state_ = State::loading;
        state_.notify_all();
    }

    bool wait_for_video() const
    {
        state_.wait(State::idle);
        return state_ == State::loading;
    }

    State observe(Micros now)
    {
        if (state_ == State::loading && now >= deadline_)
            publish(false, now);
        return state_;
    }

    bool publish(bool success, Micros now)
    {
        auto expected = State::loading;
        const auto result = now >= deadline_ ? State::timeout : success ? State::ready : State::failed;
        if (!state_.compare_exchange_strong(expected, result))
            return false;
        state_.notify_all();
        return result == State::ready;
    }

    bool ready() const { return state_ == State::ready; }
    bool loading() const { return state_ == State::loading; }
    void wait_for_cancel() const { state_.wait(State::loading); }
    State close()
    {
        const auto previous = state_.exchange(State::closed);
        state_.notify_all();
        return previous;
    }

private:
    std::atomic<State> state_ = State::idle;
    Micros deadline_ = 0;
};

} // namespace flux::roi
