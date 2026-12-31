#include "pipe.h"

#include <windows.h>
#include <winrt/base.h>
#include <algorithm>
#include <format>
#include <string>
#include <system_error>
#include <type_traits>

namespace flux {
namespace {

constexpr DWORD clientRights = FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
constexpr ULONGLONG timeoutMs = 500;

[[noreturn]] void system_failure(const char* operation, DWORD error = GetLastError())
{
    throw std::system_error(static_cast<int>(error), std::system_category(), operation);
}

struct LogonSid {
    std::vector<std::uint8_t> storage;
    PSID sid = nullptr;

    explicit LogonSid(HANDLE process)
    {
        winrt::handle token;
        if (!OpenProcessToken(process, TOKEN_QUERY, token.put()))
            system_failure("OpenProcessToken");
        DWORD bytes{};
        GetTokenInformation(token.get(), TokenLogonSid, nullptr, 0, &bytes);
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || !bytes)
            system_failure("GetTokenInformation(size)");
        storage.resize(bytes);
        if (!GetTokenInformation(token.get(), TokenLogonSid, storage.data(), bytes, &bytes))
            system_failure("GetTokenInformation(logon SID)");
        const auto groups = reinterpret_cast<const TOKEN_GROUPS*>(storage.data());
        if (groups->GroupCount != 1 || !IsValidSid(groups->Groups[0].Sid))
            throw std::runtime_error("Missing logon SID");
        sid = groups->Groups[0].Sid;
    }
};

winrt::file_handle make_server(const std::wstring& name, DWORD inputBuffer)
{
    // A logon SID is narrower than the user SID. Avoid FILE_GENERIC_WRITE:
    // FILE_APPEND_DATA also authorizes creation of another pipe instance.
    LogonSid current(GetCurrentProcess());
    alignas(ACL) std::uint8_t storage[sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE]{};
    auto acl = reinterpret_cast<PACL>(storage);
    SECURITY_DESCRIPTOR descriptor{};
    if (!InitializeAcl(acl, sizeof(storage), ACL_REVISION) ||
        !AddAccessAllowedAce(acl, ACL_REVISION, clientRights, current.sid) ||
        !InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE))
        system_failure("Initialize logon ACL");
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), &descriptor, FALSE};
    winrt::file_handle pipe(CreateNamedPipeW(name.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 256 * 1024, inputBuffer, static_cast<DWORD>(timeoutMs), &security));
    if (!pipe)
        system_failure("CreateNamedPipe");
    return pipe;
}

void verify_server(HANDLE pipe)
{
    ULONG pid{};
    if (!GetNamedPipeServerProcessId(pipe, &pid))
        system_failure("GetNamedPipeServerProcessId");
    winrt::handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process)
        system_failure("Open pipe host");
    LogonSid self(GetCurrentProcess()), other(process.get());
    if (!EqualSid(self.sid, other.sid))
        throw std::runtime_error("Pipe host belongs to another logon");
}

} // namespace

struct LocalPipe::State {
    bool server, accepting = false, active = false;
    const ULONGLONG handshakeMs;
    ULONGLONG firstRequestDeadline = 0;
    std::wstring name;
    winrt::file_handle pipe;
    winrt::handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    OVERLAPPED op{};

    State(std::wstring_view suffix, bool server, Channel channel)
        : server(server), handshakeMs(channel == Channel::video ? 3000 : 10000)
    {
        if (suffix.empty() || suffix.size() > 96 || !std::all_of(suffix.begin(), suffix.end(), [](wchar_t c) {
                return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
                       (c >= L'0' && c <= L'9') || c == L'-' || c == L'_';
            }))
            throw std::invalid_argument("Invalid local pipe name");
        if (!event)
            system_failure("Create pipe event");
        // A video suffix can never select the signaling namespace, or vice versa.
        name = channel == Channel::video ? LR"(\\.\pipe\FluxStream-)" : LR"(\\.\pipe\FluxStream.Signal-)";
        name += suffix;
        if (server)
            pipe = make_server(name, channel == Channel::video ? 4096 : 128 * 1024);
    }

    ~State() { reset(); }

    void begin()
    {
        op = {};
        op.hEvent = event.get();
        if (!ResetEvent(op.hEvent))
            system_failure("Reset pipe event");
    }

    void cancel() noexcept
    {
        // Cancellation races completion. Keep the OVERLAPPED and data alive
        // until the kernel reports a final result in either case.
        CancelIoEx(pipe.get(), &op);
        DWORD ignored{};
        GetOverlappedResult(pipe.get(), &op, &ignored, TRUE);
    }

    void reset() noexcept
    {
        if (accepting)
            cancel();
        if (server)
            DisconnectNamedPipe(pipe.get());
        else
            pipe.close();
        accepting = active = false;
        firstRequestDeadline = 0;
    }

    [[noreturn]] void failed(DWORD error)
    {
        reset();
        if (error == ERROR_TIMEOUT || error == ERROR_SEM_TIMEOUT)
            throw PipeTimeout("Pipe deadline exceeded");
        if (error != ERROR_BROKEN_PIPE && error != ERROR_PIPE_NOT_CONNECTED && error != ERROR_NO_DATA)
            system_failure("Pipe I/O", error);
        throw PipeClosed(std::format("Pipe transfer failed (Win32 {})", error));
    }

    bool accept()
    {
        if (accepting) {
            DWORD ignored{};
            if (!GetOverlappedResult(pipe.get(), &op, &ignored, FALSE)) {
                const DWORD error = GetLastError();
                if (error == ERROR_IO_INCOMPLETE)
                    return false;
                accepting = false;
                failed(error);
            }
            accepting = false;
            return true;
        }
        begin();
        if (ConnectNamedPipe(pipe.get(), &op))
            return true;
        const DWORD error = GetLastError();
        if (error == ERROR_PIPE_CONNECTED)
            return true;
        if (error != ERROR_IO_PENDING)
            failed(error);
        accepting = true;
        return false;
    }

    bool connect()
    {
        winrt::file_handle client(CreateFileW(name.c_str(), clientRights, 0, nullptr, OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, nullptr));
        if (!client) {
            const DWORD error = GetLastError();
            if (error == ERROR_PIPE_BUSY || error == ERROR_FILE_NOT_FOUND)
                return false;
            system_failure("Open local pipe", error);
        }
        verify_server(client.get());
        pipe = std::move(client);
        return true;
    }

    template<class Byte>
    void transfer(std::span<Byte> bytes, ULONGLONG deadline)
    {
        if (!active)
            throw PipeClosed("Pipe is not connected");
        while (!bytes.empty()) {
            if (GetTickCount64() >= deadline)
                failed(ERROR_TIMEOUT);
            begin();
            DWORD count{};
            const auto size = static_cast<DWORD>(bytes.size());
            BOOL ok;
            if constexpr (std::is_const_v<Byte>)
                ok = WriteFile(pipe.get(), bytes.data(), size, nullptr, &op);
            else
                ok = ReadFile(pipe.get(), bytes.data(), size, nullptr, &op);
            if (!ok) {
                const DWORD error = GetLastError();
                if (error != ERROR_IO_PENDING)
                    failed(error);
            }
            const auto now = GetTickCount64();
            const DWORD remaining = now < deadline ? static_cast<DWORD>(deadline - now) : 0;
            if (!GetOverlappedResultEx(pipe.get(), &op, &count, remaining, FALSE)) {
                const DWORD status = GetLastError();
                cancel();
                failed(status == WAIT_TIMEOUT ? ERROR_TIMEOUT : status);
            }
            if (!count)
                failed(ERROR_BROKEN_PIPE);
            bytes = bytes.subspan(count);
        }
    }
};

LocalPipe::LocalPipe(std::wstring_view suffix, bool server, Channel channel)
    : state_(std::make_unique<State>(suffix, server, channel))
{
    connected();
}

LocalPipe::~LocalPipe() = default;

bool LocalPipe::connected()
{
    auto& s = *state_;
    if (!s.active) {
        s.active = s.server ? s.accept() : s.connect();
        if (s.active && s.server)
            s.firstRequestDeadline = GetTickCount64() + s.handshakeMs;
    }
    return s.active;
}

bool LocalPipe::readable()
{
    auto& s = *state_;
    if (!s.active)
        return false;
    DWORD available{};
    if (!PeekNamedPipe(s.pipe.get(), nullptr, 0, nullptr, &available, nullptr))
        s.failed(GetLastError());
    // A client that never sends a request must not reserve the only instance.
    if (!available && s.firstRequestDeadline && GetTickCount64() >= s.firstRequestDeadline)
        s.failed(ERROR_TIMEOUT);
    return available != 0;
}

void LocalPipe::disconnect() noexcept { state_->reset(); }

void LocalPipe::write_message(std::span<const std::uint8_t> header, std::span<const std::uint8_t> payload)
{
    const auto deadline = GetTickCount64() + timeoutMs;
    state_->transfer(header, deadline);
    state_->transfer(payload, deadline);
}

std::uint64_t LocalPipe::read_header(std::span<std::uint8_t> header)
{
    const auto deadline = GetTickCount64() + timeoutMs;
    state_->transfer(header, deadline);
    return deadline;
}

void LocalPipe::read_payload(std::span<std::uint8_t> payload, std::uint64_t deadline)
{
    state_->transfer(payload, deadline);
    state_->firstRequestDeadline = 0;
}

void Pipe::send(const Message& message)
{
    write_message(wire::encode(message), message.payload);
}

Message Pipe::receive()
{
    wire::Header header{};
    const auto deadline = read_header(header);
    try {
        auto message = wire::decode(header);
        read_payload(message.payload, deadline);
        return message;
    } catch (const ProtocolError&) {
        disconnect();
        throw;
    }
}

} // namespace flux
