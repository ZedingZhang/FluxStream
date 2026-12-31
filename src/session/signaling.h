#pragma once

#include "pipe.h"
#include <string>

namespace flux {

enum class SignalKind : std::uint8_t { offer = 1, answer, candidate, stop };

struct Signal {
    SignalKind kind{};
    std::uint64_t session{};
    std::string text, mid;
    int line{};
    bool operator==(const Signal&) const = default;
};

// Check both locally generated and remote messages before crossing the RTC boundary.
void validate_signal(const Signal& signal);

class SignalPipe final : public LocalPipe {
public:
    explicit SignalPipe(std::wstring_view name, bool server) : LocalPipe(name, server, Channel::signaling) {}
    void send(const Signal& signal);
    Signal receive();
};

// One inbound negotiation per pipe connection. Only the host chooses the session.
class SignalState {
public:
    explicit SignalState(bool host, std::uint64_t session = 0);
    std::uint64_t session() const { return session_; }
    std::vector<Signal> accept(Signal signal);
    // Call once, after SetRemoteDescription succeeds, to release queued ICE.
    std::vector<Signal> remote_ready();

private:
    enum class Phase { waiting, applying, ready, stopped };
    Phase phase_ = Phase::waiting;
    SignalKind expected_;
    std::uint64_t session_;
    std::vector<Signal> candidates_;
};

} // namespace flux
