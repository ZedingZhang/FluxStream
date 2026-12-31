#pragma once

#include "protocol.h"
#include <memory>
#include <string_view>

namespace flux {

struct PipeClosed : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct PipeTimeout : PipeClosed {
    using PipeClosed::PipeClosed;
};

// One owner thread per endpoint. Poll connected() during startup and after
// disconnect(). A failed or timed-out transfer invalidates that connection.
class LocalPipe {
public:
    bool connected();
    bool readable();
    void disconnect() noexcept;

protected:
    enum class Channel { video, signaling };
    LocalPipe(std::wstring_view suffix, bool server, Channel channel);
    ~LocalPipe();
    void write_message(std::span<const std::uint8_t> header, std::span<const std::uint8_t> payload);
    // The entire message shares one deadline, including a short or stalled payload.
    std::uint64_t read_header(std::span<std::uint8_t> header);
    void read_payload(std::span<std::uint8_t> payload, std::uint64_t deadline);

private:
    struct State;
    std::unique_ptr<State> state_;
};

class Pipe final : public LocalPipe {
public:
    explicit Pipe(std::wstring_view suffix, bool server) : LocalPipe(suffix, server, Channel::video) {}
    void send(const Message& message);
    Message receive();
};

} // namespace flux
