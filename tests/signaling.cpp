#include "session/signaling.h"
#include "session/termination.h"
#include <windows.h>

#include <cstdio>
#include <format>

using namespace flux;

#define REQUIRE(expr) do { if (!(expr)) throw std::runtime_error(std::format("line {}: {}", __LINE__, #expr)); } while (false)

namespace {

constexpr std::uint64_t session = 0x0102030405060708;
const std::string sdp = "v=0\r\no=- 72 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
                        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\nc=IN IP4 0.0.0.0\r\n"
                        "a=rtcp:9 IN IP4 0.0.0.0\r\na=mid:0\r\na=rtpmap:96 VP8/90000\r\n";
const Signal offer{SignalKind::offer, session, sdp};
const Signal answer{SignalKind::answer, session, sdp};
const Signal stop{SignalKind::stop, session};

Signal ice(int port = 5000)
{
    return {SignalKind::candidate, session,
            std::format("candidate:17 1 udp 2122260223 127.0.0.1 {} typ host generation 0 "
                        "ufrag abc9 network-id 1 network-cost 50", port), "0", 0};
}

template<class Exception = ProtocolError>
bool rejected(auto fn)
{
    try { fn(); }
    catch (const Exception&) { return true; }
    return false;
}

void await(SignalPipe& endpoint)
{
    const auto deadline = GetTickCount64() + 2000;
    while (!endpoint.connected()) {
        REQUIRE(GetTickCount64() < deadline);
        Sleep(1);
    }
}

// Use a raw writer to bypass the sending side's checks.
template<class Error = ProtocolError>
void malformed(const std::wstring& name, std::array<std::uint8_t, 16> header, std::string_view text)
{
    SignalPipe host(name, true);
    const auto path = LR"(\\.\pipe\FluxStream.Signal-)" + name;
    const auto raw = CreateFileW(path.c_str(), FILE_WRITE_DATA, 0, nullptr, OPEN_EXISTING,
                                 SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, nullptr);
    REQUIRE(raw != INVALID_HANDLE_VALUE);
    await(host);
    DWORD bytes{};
    REQUIRE(WriteFile(raw, header.data(), static_cast<DWORD>(header.size()), &bytes, nullptr));
    if (!text.empty())
        REQUIRE(WriteFile(raw, text.data(), static_cast<DWORD>(text.size()), &bytes, nullptr));
    REQUIRE(rejected<Error>([&] { host.receive(); }));
    CloseHandle(raw);
    REQUIRE(!host.readable());
}

void test_signaling()
{
    const auto name = std::format(L"test-{}-{}", GetCurrentProcessId(), GetTickCount64());
    Pipe media(name, true);
    SignalPipe viewer(name, false);
    REQUIRE(!viewer.connected());
    {
        SignalPipe host(name, true);
        await(viewer);
        await(host);
        REQUIRE(!media.connected() && !host.readable() && !viewer.readable());
        host.send(offer);
        REQUIRE(viewer.readable() && viewer.receive() == offer);
        auto large = answer;
        large.text += "a=x:";
        large.text.resize(64 * 1024, 'x');
        viewer.send(large);
        REQUIRE(host.readable() && host.receive() == large);
        auto next = ice();
        next.mid = "data";
        next.line = 1;
        viewer.send(next);
        viewer.send(stop);
        REQUIRE(host.receive() == next && host.receive() == stop);
    }
    REQUIRE(rejected<PipeClosed>([&] { viewer.readable(); }));
    {
        SignalPipe host(name, true);
        await(viewer);
        await(host);
        REQUIRE(!host.readable());
        auto invalid = ice();
        invalid.text += " raddr 192.0.2.10";
        REQUIRE(rejected<ProtocolError>([&] { viewer.send(invalid); }));
        REQUIRE(rejected<PipeClosed>([&] { host.readable(); }));
    }
    malformed(name, {3, 0, 0, 0, 2, 1, 0, 0, 1}, "v=0"); // Wrong version.
    malformed(name, {3, 0, 0, 0, 1, 9, 0, 0, 1}, "v=0"); // Unknown kind.
    malformed(name, {1, 0, 1, 0, 1, 2, 0, 0, 1}, std::string(65537, 'x'));
    malformed(name, {3, 0, 0, 0, 1, 3, 4, 0, 1}, "bad"); // MID exceeds payload.
    const std::string bad = "v=0\nc=IN IP4 192.0.2.1\n";
    malformed(name, {static_cast<std::uint8_t>(bad.size()), 0, 0, 0, 1, 2, 0, 0, 1}, bad);
    const auto start = GetTickCount64();
    malformed<PipeTimeout>(name, {16, 0, 0, 0, 1, 2, 0, 0, 1}, "v=0"); // Stalled payload.
    REQUIRE(GetTickCount64() - start < 3000);
}

void test_candidate()
{
    validate_signal(ice());
    validate_signal({SignalKind::candidate, session, "candidate:1 2 UDP 1 127.0.0.1 65535 typ host", "1", 1});
    validate_signal({SignalKind::answer, session, sdp + "a=" + ice().text + "\r\n"});
    for (const auto* fields : {
            "1 tcp 1 127.0.0.1 99 typ host", "1 udp 1 192.0.2.1 99 typ host",
            "1 udp 1 localhost 99 typ host", "1 udp 1 127.0.0.1.local 99 typ host",
            "1 udp 1 0.0.0.0 99 typ host", "1 udp 1 127.0.0.1 99 typ srflx",
            "1 udp 1 127.0.0.1 99 typ relay", "1 udp 1 127.0.0.1 99 typ host raddr 192.0.2.1",
            "1 udp 1 127.0.0.1 99 typ host rport 99", "1 udp 1 127.0.0.1 0 typ host",
            "1 udp 1 127.0.0.1 65536 typ host", "1 udp 1 127.0.0.1 99 typ host ufrag",
            "1 udp 1 127.0.0.1 99 typ host\r\na=candidate:2 1 udp 1 192.0.2.1 99 typ host"}) {
        const auto candidate = std::string("candidate:1 ") + fields;
        REQUIRE(rejected([&] { validate_signal({SignalKind::candidate, session, candidate, "0"}); }));
        REQUIRE(rejected([&] { validate_signal({SignalKind::offer, session, sdp + "a=" + candidate}); }));
    }
    for (const auto* line : {"o=- 1 1 IN IP4 192.0.2.1", "c=IN IP4 127.0.0.1.example",
                             "c=IN IP6 ::1", "a=rtcp:9 IN IP4 192.0.2.1",
                             "a=remote-candidates:1 192.0.2.1 123", "a=Candidate:1 1 udp 1 192.0.2.1 99 typ host",
                             " a=candidate:1 1 udp 1 192.0.2.1 99 typ host"}) {
        REQUIRE(rejected([&] { validate_signal({SignalKind::answer, session, sdp + line}); }));
    }
    auto invalid = ice();
    invalid.mid.clear();
    REQUIRE(rejected([&] { validate_signal(invalid); }));
    invalid = ice();
    invalid.line = -1;
    REQUIRE(rejected([&] { validate_signal(invalid); }));
    REQUIRE(rejected([] { validate_signal({SignalKind::stop, session, "unexpected"}); }));
    REQUIRE(rejected([] { validate_signal({SignalKind::offer, 0, sdp}); }));
    REQUIRE(rejected([] { validate_signal({SignalKind::answer, session, sdp + '\0'}); }));
    REQUIRE(rejected([] { validate_signal({SignalKind::offer, session, sdp + std::string(65536, 'x')}); }));
}

void test_session_state()
{
    REQUIRE(clean_exit("local_close", false, true));
    REQUIRE(clean_exit("peer_close", true, false));
    REQUIRE(!clean_exit("peer_close", false, true));
    for (auto reason : {"signaling_closed", "peer_disconnected", "ice_failed"}) {
        REQUIRE(!clean_exit(reason, true, true));
        REQUIRE(exit_kind(reason) == "unexpected_disconnect");
    }
    for (auto reason : {"signaling_timeout", "signaling_io_timeout", "control_timeout", "video_stalled"}) {
        REQUIRE(!clean_exit(reason, true, true));
        REQUIRE(exit_kind(reason) == "timeout");
    }
    REQUIRE(exit_kind("device_lost") == "device_lost" && !clean_exit("device_lost", true, false));
    REQUIRE(exit_kind("peer_close") == "peer_close" && exit_kind("local_close") == "local_close");
    // A matching stop during negotiation has a known sender even before ICE.
    for (bool isHost : {true, false}) {
        SignalState peer(isHost, isHost ? session : 0);
        REQUIRE(peer.accept(isHost ? answer : offer).size() == 1);
        REQUIRE(peer.accept(stop) == std::vector<Signal>{stop});
        REQUIRE(rejected([&] { peer.remote_ready(); }));
    }
    REQUIRE(!clean_exit("local_close", false, false));
    REQUIRE(!clean_exit("peer_close", false, false));
    REQUIRE(rejected<std::invalid_argument>([] { SignalState host(true); }));
    SignalState viewer(false);
    REQUIRE(rejected([&] { viewer.remote_ready(); }));
    REQUIRE(rejected([&] { viewer.accept(answer); }));
    REQUIRE(rejected([&] { viewer.accept(stop); }));
    REQUIRE(viewer.session() == 0);
    REQUIRE(viewer.accept(ice()).empty() && viewer.session() == session);
    REQUIRE(rejected([&] { viewer.accept(ice()); }));
    REQUIRE(rejected([&] { viewer.accept({SignalKind::offer, session + 1, sdp}); }));
    REQUIRE(viewer.accept(offer) == std::vector<Signal>{offer});
    REQUIRE(rejected([&] { viewer.accept(offer); }));
    REQUIRE(viewer.accept(ice(5001)).empty()); // Applying the description is asynchronous.
    REQUIRE((viewer.remote_ready() == std::vector<Signal>{ice(), ice(5001)}));
    REQUIRE(rejected([&] { viewer.remote_ready(); }));
    REQUIRE(rejected([&] { viewer.accept(ice()); }));
    REQUIRE(viewer.accept(ice(5002)) == std::vector<Signal>{ice(5002)});
    REQUIRE(rejected([&] { viewer.accept({SignalKind::stop, session + 1}); }));
    REQUIRE(viewer.accept(stop) == std::vector<Signal>{stop});
    REQUIRE(rejected([&] { viewer.accept(ice(5003)); }));
    REQUIRE(rejected([&] { viewer.accept(stop); }));

    SignalState host(true, session);
    REQUIRE(rejected([&] { host.accept(offer); }));
    auto stale = ice();
    stale.session++;
    REQUIRE(rejected([&] { host.accept(stale); }));
    REQUIRE(host.accept(ice()).empty());
    REQUIRE(host.accept(answer) == std::vector<Signal>{answer});
    REQUIRE(host.accept(stop) == std::vector<Signal>{stop});
    REQUIRE(rejected([&] { host.remote_ready(); }));

    SignalState fresh(false);
    REQUIRE(fresh.accept(offer).size() == 1 && fresh.session() == session);
    for (int i = 0; i < 64; ++i)
        REQUIRE(fresh.accept(ice(5000 + i)).empty());
    REQUIRE(rejected([&] { fresh.accept(ice(5064)); }));
    REQUIRE(fresh.remote_ready().size() == 64);
}

} // namespace

int main(int argc, char** argv)
{
    try {
        if (argc != 2) return 2;
        const std::string_view test(argv[1]);
        if (test == "signaling") test_signaling();
        else if (test == "candidate") test_candidate();
        else if (test == "session_state") test_session_state();
        else return 2;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "signaling: %s\n", error.what());
        return 1;
    }
}
