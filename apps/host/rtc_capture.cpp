#include "rtc_capture.h"
#include "canvas.h"
#include "local_video.h"
#include "capture/window_capture.h"
#include "session/startup.h"
#include "session/wakeup.h"
#include "roi/motion.h"
#include "roi/stream.h"
#include "session/render_recovery.h"
#include "video/display.h"
#include "video/readback.h"

#include <dwmapi.h>
#include <algorithm>
#include <array>

namespace flux {
namespace {

// The RTC source runs on the producer thread. Keep the Host control panel in
// front and interactive, and never start a modal move loop on that thread.
LRESULT CALLBACK source_proc(HWND hwnd, UINT message, WPARAM key, LPARAM data)
{
    switch (message) {
    case WM_KEYDOWN:
        if (key == VK_SPACE && !(data & (1L << 30))) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, !GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            return 0;
        }
        if (key != VK_ESCAPE)
            break;
        [[fallthrough]];
    case WM_CLOSE:
        PostQuitMessage(0);
        return 0;
    case WM_NCHITTEST:
        return GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_NOACTIVATE ? HTCLIENT : HTCAPTION;
    case WM_ERASEBKGND:
        return 1;
    }
    return DefWindowProcW(hwnd, message, key, data);
}

struct SourceWindow {
    HWND hwnd;

    SourceWindow(unsigned width, unsigned height, bool local)
    {
        WNDCLASSW wc{};
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpfnWndProc = source_proc;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"FluxStreamCaptureSource";
        winrt::check_bool(RegisterClassW(&wc));
        RECT work{};
        winrt::check_bool(SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0));
        hwnd = CreateWindowExW(local ? 0 : WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                               wc.lpszClassName, L"FluxStream | Source",
                               local ? WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX : WS_POPUP,
                               work.left + (height == 1080 ? 0 : 24), work.top + (height == 1080 ? 0 : 32),
                               width, height, nullptr, nullptr, wc.hInstance, nullptr);
        if (!hwnd)
            winrt::throw_last_error();
        const auto corners = DWMWCP_DONOTROUND;
        DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
    }
    ~SourceWindow() { DestroyWindow(hwnd); }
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

// WGC captures a window and delivers a texture on the media device. It
// does not require the synthetic window's swap chain to use that device.
// Keep Direct2D drawing off the context registered with CUDA and NVENC.
Device canvas_device(const Device& media, roi::Stream* ai)
{
    if (!ai || ai->status() != roi::Status::loading)
        return media;
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    Device canvas;
    auto hr = media.device.As(&dxgi);
    if (SUCCEEDED(hr))
        hr = dxgi->GetAdapter(&adapter);
    if (SUCCEEDED(hr))
        hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                               nullptr, 0, D3D11_SDK_VERSION, &canvas.device, nullptr, &canvas.context);
    if (FAILED(hr)) {
        startup::failure("canvas_device", hr, media.device.Get());
        if (display_device_lost(hr, media.device.Get()))
            throw RenderFailure("device_lost");
        // Keep ordinary video available if we cannot isolate the optional
        // backend. No frame has been submitted and the loader is still idle.
        ai->cancel_before_video();
        return media;
    }
    startup::device("canvas_device", canvas.device.Get());
    return canvas;
}

SwapChain canvas_chain(const Device& render, HWND window)
{
    try {
        return SwapChain(render, window);
    } catch (const winrt::hresult_error& error) {
        // The isolated device can fail while the media device is still healthy.
        startup::failure("canvas_swap_chain", error.code(), render.device.Get());
        if (display_device_lost(error.code(), render.device.Get()))
            throw RenderFailure("device_lost");
        throw;
    }
}

// Both transports use the same canvas, capture cadence and pixel marker.
// WGC can omit or repeat a draw, so the draw counter alone cannot identify
// the picture returned by acquire().
void run(const Device& gpu, unsigned fps, std::stop_token stop, LocalVideo* local, roi::Stream* ai,
         const CanvasSnapshot& snapshot, const RtcCaptureCallback& onFrame)
{
    if (!WindowCapture::supported())
        throw std::runtime_error("Windows Graphics Capture is unavailable");
    const unsigned width = local ? local->width : 1920, height = local ? local->height : 1080;
    const unsigned seed = local ? local->seed : 1337;
    SourceWindow source(width, height, local != nullptr);
    const auto render = canvas_device(gpu, ai);
    auto input = canvas_chain(render, source.hwnd);
    Canvas canvas;
    Readback readback(gpu);
    roi::Motion motion;
    unsigned layout = 0, epoch = 0, response = 0;
    int scroll = 0;
    struct Stamp { std::uint32_t frame; Micros time; unsigned layout; };
    std::array<Stamp, 128> draws{};
    std::uint32_t frame = 0, firstExpected = 1;
    const auto draw = [&] {
        const auto view = snapshot ? snapshot() : CanvasInput{};
        if (ai && (epoch != view.epoch || response != view.response || scroll != view.scroll)) {
            ++layout;
            epoch = view.epoch;
            response = view.response;
            scroll = view.scroll;
        }
        canvas.render(input.surface(), ++frame, 0, seed, true, view.epoch ? &view : nullptr);
        draws[frame % draws.size()] = {frame, now_us(), layout};
        try {
            input.present();
        } catch (const winrt::hresult_error& error) {
            startup::failure("canvas_present", error.code(), render.device.Get());
            if (display_device_lost(error.code(), render.device.Get()))
                throw RenderFailure("device_lost");
            throw;
        }
    };
    if (local)
        ShowWindow(source.hwnd, SW_SHOWNOACTIVATE);
    else
        winrt::check_bool(SetWindowPos(source.hwnd, HWND_BOTTOM, 0, 0, 0, 0,
                                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW));
    draw();
    WindowCapture capture(gpu, source.hwnd, fps);
    Wakeup wake;
    const auto start = now_us();
    Cadence cadence(start, fps);
    constexpr Micros transitionLimit = 200'000;
    Micros awaitingUntil = start + transitionLimit;
    bool suspended = false, captured = false;
    while (!stop.stop_requested() && pump()) {
        if (local)
            local->poll();
        if (cadence.due(now_us())) {
            if (IsIconic(source.hwnd)) {
                suspended = true;
            } else {
                if (suspended) {
                    capture.reset(width, height);
                    ++layout;
                    awaitingUntil = now_us() + transitionLimit;
                    firstExpected = frame + 1;
                    suspended = false;
                }
                if (!local || !local->pause_source(GetWindowLongPtrW(source.hwnd, GWLP_USERDATA) != 0))
                    draw();
            }
        }
        auto delay = cadence.deadline() - now_us();
        if (local)
            delay = std::min(delay, local->poll_interval());
        if (!wake.wait(delay, capture.ready()) || suspended || IsIconic(source.hwnd) || stop.stop_requested())
            continue;
        if (!capture.acquire(width, height))
            continue;
        const auto received = now_us();
        if (!captured) {
            captured = true;
            startup::mark("first_capture", {}, received);
        }
        const bool sampleMotion = ai && ai->sampling();
        if (sampleMotion)
            motion.sample(gpu.device.Get(), capture.texture());
        const auto sample = readback.marker(capture.texture());
        if (sample.transition_blank(received, awaitingUntil))
            continue;
        if (!sample.value || sample.value->epoch)
            throw std::runtime_error("Invalid streaming canvas marker");
        const auto content = sample.value->frame;
        if (content < firstExpected)
            continue;
        const auto stamp = draws[content % draws.size()];
        if (stamp.frame != content || stamp.time > received)
            throw std::runtime_error("Capture has no matching source timestamp");
        awaitingUntil = 0;
        firstExpected = content + 1;
        onFrame(capture.texture(), content, stamp.time, capture.timestamp(), received,
                sampleMotion ? motion.read(stamp.layout) : roi::View{});
    }
}

} // namespace

void run_rtc_capture(const Device& gpu, unsigned fps, std::stop_token stop, roi::Stream& ai,
                     const CanvasSnapshot& snapshot, const RtcCaptureCallback& onFrame)
{
    try {
        run(gpu, fps, stop, nullptr, &ai, snapshot, onFrame);
    } catch (const winrt::hresult_error& error) {
        startup::failure("rtc_capture", error.code(), gpu.device.Get());
        if (display_device_lost(error.code(), gpu.device.Get()))
            throw RenderFailure("device_lost");
        throw;
    }
}

void run_local_capture(const Device& gpu, LocalVideo& local)
{
    run(gpu, local.fps, {}, &local, nullptr, {},
        [&](ID3D11Texture2D* texture, std::uint32_t content, Micros source, Micros wgc, Micros received, const roi::View&) {
            local.capture(texture, content, source, wgc, received);
        });
    local.finish();
}

} // namespace flux
