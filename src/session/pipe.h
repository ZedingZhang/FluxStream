#pragma once

#include "protocol.h"
#include <memory>
#include <string_view>

namespace flux {

struct PipeClosed : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// One owner thread per endpoint. Poll connected() during startup and after
// disconnect(). The server polls readable() for the first request within 3 s.
// A failed or timed-out transfer invalidates that connection.
class Pipe {
public:
    explicit Pipe(std::wstring_view suffix, bool server);
    ~Pipe();
    bool connected();
    bool readable();
    void send(const Message& message);
    Message receive();
    void disconnect() noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace flux
