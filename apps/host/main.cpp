#include <cstdio>

#ifdef _WIN32
#include "canvas.h"
#include "video/display.h"
#include "encode_lab.h"
#include "lab.h"
#include "local_video.h"
#include "rtc_session.h"
#include "capture/window_capture.h"
#include "session/wakeup.h"

#include <dwmapi.h>
#include <winrt/base.h>
#include <algorithm>
#include <charconv>
#include <format>
#include <string_view>

namespace flux {

namespace {
bool paused = false;

LRESULT CALLBACK procedure(HWND hwnd, UINT message, WPARAM key, LPARAM data)
{
    switch (message) {
    case WM_KEYDOWN:
        if (key == VK_SPACE && !(data & (1L << 30))) {
            paused = !paused;
            return 0;
        }
        if (key != VK_ESCAPE)
            break;
        [[fallthrough]];
    case WM_CLOSE:
        PostQuitMessage(0);
        return 0;
    case WM_NCHITTEST:
        if (GetWindowLongW(hwnd, GWL_STYLE) & WS_POPUP)
            return HTCAPTION;
        break;
    case WM_DPICHANGED: {
        const auto bounds = reinterpret_cast<const RECT*>(data);
        SetWindowPos(hwnd, nullptr, bounds->left, bounds->top,
                     bounds->right - bounds->left, bounds->bottom - bounds->top,
                     SWP_NOACTIVATE | SWP_NOZORDER);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    }
    return DefWindowProcW(hwnd, message, key, data);
}

struct Window {
    HWND hwnd;
    Window(const wchar_t* title, DWORD style, LONG x, LONG y, int w, int h)
    {
        hwnd = CreateWindowExW(0, L"FluxStreamWindow", title, style,
                               x, y, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!hwnd)
            winrt::throw_last_error();
        const auto corners = DWMWCP_DONOTROUND;
        DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
    }
    ~Window() { DestroyWindow(hwnd); }
};

bool pump()
{
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT)
            return false;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return true;
}

int run(const Device& gpu, Readback& readback, Lab* lab, LiveProbe* probe = nullptr, LocalVideo* local = nullptr)
{
    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = procedure;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"FluxStreamWindow";
    winrt::check_bool(RegisterClassW(&wc));

    RECT work{};
    winrt::check_bool(SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0));
    UINT width = local ? local->width : 1280, height = local ? local->height : 720;
    Window source(L"FluxStream | Source", WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX,
                  work.left + (height == 1080 ? 0 : 24), work.top + (height == 1080 ? 0 : 32), width, height);
    std::optional<Window> output;
    std::optional<Preview> preview;
    if (!local) {
        output.emplace(L"FluxStream | WGC preview   ·   Esc to exit", WS_OVERLAPPEDWINDOW,
                       std::max(work.left, work.right - 870), std::max(work.top, work.bottom - 550), 846, 508);
        preview.emplace(gpu, output->hwnd);
    }
    const auto seed = local ? local->seed : probe ? probe->seed : lab ? lab->seed : 1337U;
    std::uint32_t frame = 0;
    std::uint8_t epoch = 0;
    SwapChain input(gpu, source.hwnd);
    Canvas canvas;
    const auto hidden = [&] { return IsIconic(source.hwnd) || (output && IsIconic(output->hwnd)); };
    const auto draw = [&] {
        canvas.render(input.surface(), ++frame, epoch, seed);
        if (lab)
            lab->mark_drawn(frame);
        if (local)
            local->mark_drawn(frame);
        input.present();
    };
    ShowWindow(source.hwnd, SW_SHOWNOACTIVATE);
    draw();
    WindowCapture capture(gpu, source.hwnd);
    if (output)
        ShowWindow(output->hwnd, SW_SHOWNOACTIVATE);
    const HANDLE ready = capture.ready();
    std::optional<Wakeup> wake;
    if (local)
        wake.emplace();
    const auto start = now_us();
    Cadence cadence(start, 30);
    bool suspended = false;
    // ContentSize can match before a newly resized swap chain has visible pixels.
    constexpr Micros transitionLimit = 200'000;
    Micros awaitingUntil = start + transitionLimit;
    std::uint32_t firstExpected = frame;
    while (pump()) {
        const auto now = now_us();
        const auto elapsed = now - start;
        if (local)
            local->poll();
        if (lab && elapsed >= lab->duration)
            return lab->finish(elapsed) ? 0 : 1;
        if (probe) {
            probe->poll();
            if (elapsed >= 10'000'000) {
                probe->finish(elapsed);
                return 0;
            }
        }
        if (cadence.due(now)) {
            if (lab)
                lab->exercise(source.hwnd, output->hwnd, elapsed);
            if (hidden()) {
                suspended = true;
            } else {
                RECT rect{};
                winrt::check_bool(GetClientRect(source.hwnd, &rect));
                if (rect.right > 0 && rect.bottom > 0) {
                    const bool resized = width != UINT(rect.right) || height != UINT(rect.bottom);
                    if (resized) {
                        if (probe || local)
                            throw std::runtime_error("Encoding requires a fixed source size");
                        canvas.reset();
                        width = rect.right;
                        height = rect.bottom;
                        input.resize(width, height);
                        ++epoch;
                    }
                    if (suspended || resized) {
                        if (suspended)
                            capture.reset(width, height);
                        suspended = false;
                        awaitingUntil = now_us() + transitionLimit;
                        firstExpected = frame + 1;
                    }
                    if (!local || !local->pause_source(paused))
                        draw();
                }
            }
        }
        const auto delay = std::max<Micros>(0, cadence.deadline() - now_us());
        const auto waitMs = static_cast<DWORD>((delay + 999) / 1000);
        const DWORD status = local
            ? (wake->wait(std::min<Micros>(delay, local->poll_interval()), ready) ? WAIT_OBJECT_0 : WAIT_TIMEOUT)
            : MsgWaitForMultipleObjectsEx(1, &ready, waitMs, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (status == WAIT_FAILED)
            winrt::throw_last_error();
        if (status != WAIT_OBJECT_0 || suspended || hidden())
            continue;
        if (!capture.acquire(width, height))
            continue;
        const auto received = now_us();
        if (lab || probe || local || awaitingUntil) {
            const auto sample = readback.marker(capture.texture());
            if (sample.transition_blank(received, awaitingUntil)) {
                if (lab)
                    ++lab->transitionBlanks;
                continue;
            }
            if (lab) {
                if (!lab->accept(capture.texture(), sample.value, epoch, frame))
                    continue;
            } else {
                if (!sample.value)
                    throw std::runtime_error("Invalid canvas marker during capture transition");
                if (sample.value->epoch != epoch || sample.value->frame < firstExpected)
                    continue;
                if (probe)
                    probe->offer(capture.texture(), sample.value->frame, received);
                if (local)
                    local->capture(capture.texture(), sample.value->frame, capture.timestamp(), received);
            }
            awaitingUntil = 0;
        }
        if (!preview)
            continue;
        preview->draw(capture.texture());
        if (lab)
            lab->snapshot(preview->surface());
        const auto submitted = now_us();
        preview->present();
        if (lab)
            lab->record(width, height, epoch, capture.timestamp(), received, submitted);
    }
    if (local)
        local->finish();
    return (lab || probe) ? 2 : 0;
}

unsigned number(std::wstring_view text)
{
    const auto digits = winrt::to_string(text);
    unsigned result{};
    const auto last = digits.data() + digits.size();
    const auto parsed = std::from_chars(digits.data(), last, result);
    if (parsed.ec != std::errc{} || parsed.ptr != last)
        throw std::invalid_argument("Expected an unsigned integer");
    return result;
}

} // namespace
} // namespace flux

int wmain(int argc, wchar_t** argv)
{
    using namespace flux;
    const std::wstring_view command = argc > 1 ? argv[1] : L"";
    if (command == L"--rtc" || command == L"--rtc-h264")
        return run_rtc(argc, argv, nullptr);
    if (command == L"--version") {
        std::puts("FluxStream Host " FLUXSTREAM_VERSION);
        return 0;
    }
    if (argc != 1 && !(argc == 2 && command == L"--diagnose") &&
        !((argc == 3 || argc == 4 || argc == 6) && command == L"--local-video") &&
        !(argc == 4 && (command == L"--encoder-probe" || command == L"--qp-check")) &&
        !((argc == 5 || argc == 6) && command == L"--capture-test")) {
        std::puts("Host [--version | --diagnose | --capture-test SECONDS DIRECTORY SEED [RESIZES] | "
                  "--encoder-probe DIRECTORY SEED | --qp-check DIRECTORY SEED | "
                  "--local-video NAME [720|1080 [DIRECTORY SEED]] | --rtc NAME [DIRECTORY [--snapshot]] | "
                  "--rtc-h264 NAME [DIRECTORY [--snapshot]]]");
        return command == L"--help" ? 0 : 2;
    }
    try {
        winrt::check_bool(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2));
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        const auto gpu = create_device();
        const bool supported = WindowCapture::supported();
        if (command == L"--diagnose") {
            print_diagnostics(gpu, supported);
            return 0;
        }
        if (command == L"--qp-check") {
            qp_check(gpu, argv[2], number(argv[3]));
            return 0;
        }
        if (!supported)
            throw std::runtime_error("Windows Graphics Capture is unavailable");
        Readback readback(gpu);
        if (command == L"--local-video") {
            const unsigned h = argc > 3 ? number(argv[3]) : 720;
            if (h != 720 && h != 1080)
                throw std::invalid_argument("Choose 720 or 1080");
            LocalVideo local(gpu, argv[2], h, argc == 6 ? argv[4] : L"", argc == 6 ? number(argv[5]) : 1337U);
            return run(gpu, readback, nullptr, nullptr, &local);
        }
        if (command == L"--encoder-probe") {
            const auto seed = number(argv[3]);
            const std::filesystem::path directory(argv[2]);
            offline_probes(gpu, directory, seed);
            LiveProbe probe(gpu, directory / "sample", seed);
            return run(gpu, readback, nullptr, &probe);
        }
        if (command == L"--capture-test") {
            const auto seconds = number(argv[2]);
            if (seconds < 15 || seconds > 600)
                throw std::invalid_argument("Duration must be in [15, 600] seconds");
            const auto resizes = argc == 6 ? number(argv[5]) : 10u;
            if (resizes < 10 || resizes > 120 || resizes > seconds * 5)
                throw std::invalid_argument("Choose 10 to 120 resizes and allow at least 0.2 s per resize");
            Lab lab(readback, argv[3], seconds, number(argv[4]), resizes);
            return run(gpu, readback, &lab);
        }
        return run(gpu, readback, nullptr);
    } catch (const winrt::hresult_error& error) {
        std::fprintf(stderr, "Host HRESULT 0x%08X: %s\n", static_cast<unsigned>(error.code()),
                     winrt::to_string(error.message()).c_str());
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Host: %s\n", error.what());
    }
    return 1;
}
#else
int main()
{
    std::puts("FluxStream Host " FLUXSTREAM_VERSION " (capture requires Windows)");
}
#endif
