#include "session/pipe.h"
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <format>
#include <thread>

using namespace flux;

#define REQUIRE(expr) do { if (!(expr)) throw std::runtime_error(std::format("line {}: {}", __LINE__, #expr)); } while (false)

namespace {
template<class Exception>
bool rejected(auto fn)
{
    try { fn(); }
    catch (const Exception&) { return true; }
    return false;
}

Message video()
{
    Message m{};
    m.kind = Kind::video;
    m.session = 0x0102030405060708;
    m.epoch = 17;
    m.frame = 0x100000005;
    m.content = 42;
    m.width = 1280;
    m.height = 720;
    m.source_us = 5'111'000'123LL;
    m.capture_us = m.source_us + 500;
    m.media_us = m.source_us + 1234;
    m.idr = m.replay = true;
    m.payload = {0,0,0,1,0x67,0x64,0,0,1,0x68,0x80,0,0,1,0x65,0x88};
    return m;
}

void test_header()
{
    auto m = video();
    const auto good = wire::encode(m);
    REQUIRE(good.size() == 64 && good[0] == 16 && good[4] == 1 && good[7] == 3);
    REQUIRE(good[8] == 8 && good[15] == 1 && good[20] == 5 && good[24] == 1);
    const auto copy = wire::decode(good);
    REQUIRE(copy.kind == Kind::video && copy.idr && copy.replay && copy.frame == m.frame);
    REQUIRE(copy.epoch == 17 && copy.session == m.session && copy.content == 42);
    REQUIRE(copy.source_us == m.source_us && copy.capture_us == m.capture_us && copy.media_us == m.media_us);
    REQUIRE(copy.payload.size() == m.payload.size() && copy.width == 1280 && copy.height == 720);
    for (std::size_t n = 0; n < good.size(); ++n)
        REQUIRE(rejected<ProtocolError>([&] { wire::decode(std::span(good).first(n)); }));
    for (auto offset : {0, 3, 4, 6, 7, 32, 36, 63}) {
        auto bad = good;
        bad[offset] = offset == 0 ? 0 : 255;
        REQUIRE(rejected<ProtocolError>([&] { wire::decode(bad); }));
    }
    m.payload.resize(wire::max_payload);
    REQUIRE(wire::decode(wire::encode(m)).payload.size() == wire::max_payload);
    m.payload.push_back(0);
    REQUIRE(rejected<ProtocolError>([&] { wire::encode(m); }));
    m.kind = Kind::keyframe;
    m.payload.clear();
    REQUIRE(rejected<ProtocolError>([&] { wire::encode(m); }));
    REQUIRE(rejected<std::invalid_argument>([] { Pipe unsafe(L"bad\\name", true); }));
}

void await(Pipe& endpoint)
{
    const auto deadline = GetTickCount64() + 2000;
    while (!endpoint.connected()) {
        REQUIRE(GetTickCount64() < deadline);
        Sleep(1);
    }
}

void test_exchange(const std::wstring& name)
{
    Pipe viewer(name, false);
    REQUIRE(!viewer.connected());
    Pipe host(name, true);
    REQUIRE(!host.connected());
    REQUIRE(rejected<std::system_error>([&] { Pipe duplicate(name, true); }));
    for (int cycle = 0; cycle < 4; ++cycle) {
        REQUIRE(!host.connected()); // Re-arm ConnectNamedPipe after disconnect.
        await(viewer);
        await(host);
        REQUIRE(!host.readable() && !viewer.readable());
        viewer.send(Message{Kind::keyframe});
        REQUIRE(host.readable() && host.receive().kind == Kind::keyframe);
        const auto m = video();
        host.send(m);
        REQUIRE(viewer.readable() && viewer.receive().payload == m.payload);
        host.send(Message{Kind::stop});
        REQUIRE(viewer.receive().kind == Kind::stop);
        viewer.disconnect();
        REQUIRE(rejected<PipeClosed>([&] { host.readable(); }));
        host.disconnect();
    }
}

void test_short_payload(const std::wstring& name)
{
    Pipe host(name, true);
    const auto path = LR"(\\.\pipe\FluxStream-)" + name;
    const auto raw = CreateFileW(path.c_str(), FILE_WRITE_DATA, 0, nullptr, OPEN_EXISTING,
                                 SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, nullptr);
    REQUIRE(raw != INVALID_HANDLE_VALUE);
    await(host);
    const auto m = video();
    const auto header = wire::encode(m);
    DWORD bytes{};
    // A successful first picture must not mask a truncated second one.
    REQUIRE(WriteFile(raw, header.data(), static_cast<DWORD>(header.size()), &bytes, nullptr));
    REQUIRE(WriteFile(raw, m.payload.data(), static_cast<DWORD>(m.payload.size()), &bytes, nullptr));
    REQUIRE(host.receive().payload == m.payload);
    const BOOL sent = WriteFile(raw, header.data(), static_cast<DWORD>(header.size()), &bytes, nullptr);
    CloseHandle(raw);
    REQUIRE(sent && bytes == header.size());
    REQUIRE(rejected<PipeClosed>([&] { host.receive(); }));
}

void test_idle_client(const std::wstring& name)
{
    Pipe host(name, true);
    Pipe idle(name, false);
    await(host);
    const auto start = GetTickCount64();
    REQUIRE(rejected<PipeClosed>([&] {
        while (GetTickCount64() - start < 5000) {
            REQUIRE(!host.readable());
            Sleep(10);
        }
    }));
    REQUIRE(!host.connected());
    Pipe viewer(name, false);
    await(viewer);
    await(host);
    viewer.send(Message{Kind::keyframe});
    REQUIRE(host.receive().kind == Kind::keyframe);
}

void test_backpressure(const std::wstring& name)
{
    Pipe host(name, true);
    Pipe viewer(name, false);
    await(host);
    auto message = video();
    message.payload.resize(wire::max_payload, 1);
    const auto start = GetTickCount64();
    REQUIRE(rejected<PipeClosed>([&] { host.send(message); }));
    REQUIRE(GetTickCount64() - start < 3000);
    viewer.disconnect();
    REQUIRE(!host.connected());
    await(viewer);
    await(host);
    REQUIRE(!viewer.readable());
    std::jthread producer([&] { host.send(message); });
    REQUIRE(viewer.receive().payload == message.payload);
}

} // namespace

int main()
{
    try {
        const auto name = std::format(L"test-{}-{}", GetCurrentProcessId(), GetTickCount64());
        test_header();
        test_exchange(name);
        test_short_payload(name);
        test_idle_client(name);
        test_backpressure(name);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "pipe: %s\n", error.what());
        return 1;
    }
}
