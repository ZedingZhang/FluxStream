#include "rtc_panel.h"
#include "flux_rtc.h"
#include "session/render_recovery.h"
#include "session/startup.h"
#include "video/display.h"
#include "video/readback.h"

#include <d3d11_4.h>
#include "viewer/canvas_controls.h"

#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <wincodec.h>
#include <winrt/base.h>
#include <wrl/client.h>

#include <algorithm>
#include <exception>
#include <format>
#include <string_view>
#include <type_traits>
#include <vector>
#include <utility>

namespace flux {
namespace {
using Microsoft::WRL::ComPtr;
using winrt::check_bool;
using winrt::check_hresult;
using D2D1::ColorF;
using D2D1::Point2F;
using D2D1::RectF;
using Text = std::wstring_view;
using Color = std::uint32_t;

constexpr Color bar = 0x101B29, field = 0x0C1521, line = 0x273A4B;
constexpr Color ink = 0xE4EFF8, muted = 0x94AFC2, mint = 0x5DE1C5;
constexpr Color blue = 0x82CBFF, amber = 0xFFBC72, red = 0xFF897D;
constexpr auto header = VideoRect::header, footer = VideoRect::footer;
enum Font { title, label, value, number, detail, fontCount };

struct PhaseLabel {
    Text name;
    Color color;
    Text message;
};

PhaseLabel describe(RtcPhase phase, bool host)
{
    switch (phase) {
    case RtcPhase::waiting: return {L"等待连接", muted, host ? L"等待 Viewer 加入" : L"正在查找 Host"};
    case RtcPhase::connecting: return {L"正在协商", blue, L"正在建立 WebRTC 连接"};
    case RtcPhase::live: return {L"已连接 · 只读", mint, {}};
    case RtcPhase::disconnected: return {L"已断开", amber, L"本次连接已结束"};
    default: return {L"连接失败", red, L"本次连接已结束"};
    }
}

RenderResult panel_failure(std::string_view stage, HRESULT hr, ID3D11Device* device = nullptr)
{
    startup::failure(stage, hr, device);
    return render_error(hr == D2DERR_RECREATE_TARGET, display_device_lost(hr, device));
}

// The decoder and this swap chain share a protected immediate context.
// The UI keeps one GPU copy for repaints after the sink lease is released.
struct NativePanel {
    Device gpu;
    Preview output;
    Readback readback{gpu};
    ComPtr<ID3D11Texture2D> retained;
    ComPtr<ID2D1Bitmap> video;
    bool hasImage = false, turn = false, injected = false;
    unsigned lastFrame = 0;

    NativePanel(const Device& device, HWND window) : gpu(device), output(gpu, window, true)
    {
        ComPtr<ID3D11Multithread> guard;
        check_hresult(gpu.context.As(&guard));
        guard->SetMultithreadProtected(TRUE);
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = FR_WIDTH;
        desc.Height = FR_HEIGHT;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, &retained));
    }

    ID2D1DeviceContext* prepare(bool rebuild)
    {
        if (rebuild) {
            video.Reset();
            output.reset_context(gpu);
        }
        auto* dc = output.prepare_target();
        if (video)
            return dc;
        ComPtr<IDXGISurface> surface;
        check_hresult(retained.As(&surface));
        dc->SetUnitMode(D2D1_UNIT_MODE_DIPS);
        const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
        ComPtr<ID2D1Bitmap1> image;
        check_hresult(dc->CreateBitmapFromDxgiSurface(surface.Get(), &props, &image));
        video = image;
        return dc;
    }
};
} // namespace

struct RtcPanel::Impl {
    bool host, h264;
    const unsigned gpuFps;
    std::unique_ptr<NativePanel> native;
    const UINT width, height;
    unsigned command = 0;
    CanvasControls controls;
    D2D1_RECT_F grantButton{};
    HWND window = nullptr;
    D2D1_SIZE_U bounds{};
    bool closed = false, deferredPaint = false;
    RenderRecovery recovery;
    std::exception_ptr paintError;
    RtcStatus status;
    std::vector<std::uint8_t> pixels;
    ComPtr<ID2D1Factory> factory;
    ComPtr<IDWriteTextFormat> fonts[fontCount];
    ComPtr<ID2D1HwndRenderTarget> screen;
    ComPtr<ID2D1Bitmap> video;

    Impl(bool sender, bool h264, unsigned fps) : host(sender), h264(h264), gpuFps(fps),
        width(h264 ? FR_WIDTH : 1280), height(h264 ? FR_HEIGHT : 720)
    {
        check_hresult(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf()));
        ComPtr<IDWriteFactory> writer;
        check_hresult(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                          reinterpret_cast<IUnknown**>(writer.GetAddressOf())));
        constexpr float sizes[]{22, 13, 15, 18, 15};
        for (int i = 0; i < fontCount; ++i) {
            check_hresult(writer->CreateTextFormat(i == number ? L"Consolas" : L"Microsoft YaHei UI",
                nullptr, i == title ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, sizes[i], L"zh-CN", &fonts[i]));
            if (i != detail) {
                check_hresult(fonts[i]->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER));
                check_hresult(fonts[i]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP));
            }
        }

        WNDCLASSW wc{};
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpfnWndProc = procedure;
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"FluxStreamRtc";
        if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            winrt::throw_last_error();
        RECT work{};
        check_bool(SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0));
        const UINT dpi = GetDpiForSystem();
        const auto dip = [dpi](int n) { return MulDiv(n, dpi, 96); };
        const int half = (work.right - work.left) / 2;
        const int fit = (work.bottom - work.top - dip(header + footer + 84)) * 16 / 9;
        const int span = std::max(dip(640), std::min({dip(960), half - dip(36), fit}));
        RECT box{0, 0, span, span * 9 / 16 + dip(header + footer)};
        check_bool(AdjustWindowRectExForDpi(&box, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi));
        const LONG w = box.right - box.left;
        const LONG h = std::min(box.bottom - box.top, work.bottom - work.top);
        const LONG x = host ? work.left + dip(12) : std::max(work.left, work.right - w - dip(12));
        const LONG y = std::max(work.top, (work.top + work.bottom - h) / 2);
        window = CreateWindowExW(0, wc.lpszClassName, host ? L"FluxStream | Host" : L"FluxStream | Viewer",
                                 WS_OVERLAPPEDWINDOW, x, y, w, h, nullptr, nullptr, wc.hInstance, this);
        if (!window)
            winrt::throw_last_error();
        // Keep window ownership exception-safe until construction completes.
        std::unique_ptr<std::remove_pointer_t<HWND>, decltype(&DestroyWindow)> pending(window, DestroyWindow);
        const BOOL dark = TRUE;
        DwmSetWindowAttribute(window, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
        set_title();
        pending.release();
    }

    ~Impl() { native.reset(); DestroyWindow(window); }

    bool terminal() const
    {
        return status.phase == RtcPhase::failed || status.phase == RtcPhase::disconnected;
    }

    PhaseLabel phase_label(RtcPhase phase) const
    {
        if (phase == RtcPhase::live && status.epoch)
            return {L"画布可控", amber, {}};
        return describe(phase, host);
    }

    void set_title() const
    {
        const auto text = std::format(L"FluxStream | {} · {}", host ? L"Host" : L"Viewer",
                                      status.paused ? Text(L"已暂停") : phase_label(status.phase).name);
        check_bool(SetWindowTextW(window, text.c_str()));
    }

    static LRESULT CALLBACK procedure(HWND hwnd, UINT msg, WPARAM key, LPARAM data)
    {
        if (msg == WM_NCCREATE) {
            auto* create = reinterpret_cast<CREATESTRUCTW*>(data);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self)
            return DefWindowProcW(hwnd, msg, key, data);
        if (self->gpuFps && !self->host)
            self->controls.handle(hwnd, msg, key, data);
        switch (msg) {
        case WM_GETMINMAXINFO: {
            auto& size = reinterpret_cast<MINMAXINFO*>(data)->ptMinTrackSize;
            const UINT dpi = GetDpiForWindow(hwnd);
            size = {MulDiv(640, dpi, 96), MulDiv(self->gpuFps && self->host ? 480 : 400, dpi, 96)};
            return 0;
        }
        case WM_LBUTTONDOWN:
            if (self->host && self->gpuFps && self->status.phase == RtcPhase::live && !self->status.paused) {
                const auto scale = 96.f / GetDpiForWindow(hwnd);
                const auto x = GET_X_LPARAM(data) * scale, y = GET_Y_LPARAM(data) * scale;
                const auto rect = self->grantButton;
                if (x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom)
                    self->command = VK_F8;
            }
            return 0;
        case WM_SIZE:
            // A minimized window has no drawable client rect. Keep the last size for lab snapshots.
            if (key != SIZE_MINIMIZED && LOWORD(data) && HIWORD(data))
                self->bounds = D2D1::SizeU(LOWORD(data), HIWORD(data));
            return 0;
        case WM_DPICHANGED: {
            const auto& b = *reinterpret_cast<RECT*>(data);
            SetWindowPos(hwnd, nullptr, b.left, b.top, b.right - b.left, b.bottom - b.top,
                         SWP_NOACTIVATE | SWP_NOZORDER);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_KEYDOWN:
            if (self->host && self->status.ai != roi::Status::absent && self->status.ai != roi::Status::unavailable &&
                self->status.phase == RtcPhase::live &&
                key == VK_F7 && !(data & (1 << 30)) && self->command != VK_F8) {
                self->command = VK_F7;
                return 0;
            }
            if (self->gpuFps && self->host && self->status.phase == RtcPhase::live &&
                !self->status.paused && key == VK_F8 && !(data & (1 << 30))) {
                self->command = VK_F8;
                return 0;
            }
            if (self->gpuFps && key == VK_F9 && !(data & (1 << 30))) {
                if (self->command != VK_F8)
                    self->command = VK_F9;
                return 0;
            }
            if (self->h264 && self->host && self->command != VK_F8 && !(data & (1 << 30)) &&
                (key == 'R' || key == VK_SPACE || (key >= '1' && key <= '3'))) {
                self->command = static_cast<unsigned>(key);
                return 0;
            }
            if (key != VK_ESCAPE)
                break;
            [[fallthrough]];
        case WM_CLOSE:
            self->closed = true;
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            try {
                if (!self->paintError && !IsIconic(hwnd))
                    self->paint();
            } catch (...) {
                self->paintError = std::current_exception();
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        }
        return DefWindowProcW(hwnd, msg, key, data);
    }

    Presentation paint_native(ID3D11Texture2D* texture, const std::filesystem::path* snapshot = nullptr)
    {
        auto& view = *native;
        Presentation result{};
        // A rejected surface does not consume the acquired swap-chain turn.
        if (!view.turn) {
            const auto wait = WaitForSingleObject(view.output.ready(), 50);
            if (wait == WAIT_TIMEOUT) {
                if (auto hr = view.gpu.device->GetDeviceRemovedReason(); FAILED(hr)) {
                    startup::failure("viewer_wait", hr, view.gpu.device.Get());
                    throw RenderFailure("device_lost");
                }
                return {};
            }
            if (wait != WAIT_OBJECT_0)
                winrt::throw_last_error();
            view.turn = true;
        }
        result.draw = now_us();
        if (texture) {
            const auto pixel = view.readback.marker(texture).value;
            if (!pixel || pixel->epoch || !pixel->frame)
                throw std::runtime_error("Invalid decoded canvas marker");
            // Under load a decoded surface can still contain an older picture.
            // Never publish it to the swap chain or the input latency trace.
            if (pixel->frame <= view.lastFrame)
                return {.stale = true};
            result.frame = pixel->frame;
            if (status.epoch) {
                const auto response = view.readback.marker(texture, strip_width).value;
                if (response && response->epoch == static_cast<std::uint8_t>(status.epoch))
                    result.response = response->frame;
            }
            view.lastFrame = result.frame;
            view.gpu.context->CopyResource(view.retained.Get(), texture);
            view.hasImage = true;
        }
        const bool recovered = recovery.render([&](bool rebuild) {
            try {
                auto* target = view.prepare(rebuild);
                const auto hr = draw(*target, view.video);
                if (FAILED(hr))
                    return panel_failure("viewer_draw", hr, view.gpu.device.Get());
            } catch (const winrt::hresult_error& e) {
                return panel_failure("viewer_target", e.code(), view.gpu.device.Get());
            }
            if (texture && !view.injected && startup::test("viewer_target")) {
                if (auto hr = view.gpu.device->GetDeviceRemovedReason(); FAILED(hr))
                    return panel_failure("viewer_device", hr, view.gpu.device.Get());
                view.injected = true;
                startup::mark("test_viewer_target");
                return RenderResult::target_lost;
            }
            return RenderResult::drawn;
        });
        if (snapshot)
            view.readback.save_preview(view.output.surface(), *snapshot);
        try {
            result.present = now_us();
            view.output.present();
            result.returned = now_us();
        } catch (const winrt::hresult_error& e) {
            startup::failure("viewer_present", e.code(), view.gpu.device.Get());
            if (display_device_lost(e.code(), view.gpu.device.Get()))
                throw RenderFailure("device_lost");
            throw;
        }
        view.turn = false;
        if (recovered)
            startup::mark("viewer_recovered");
        return result;
    }

    void paint()
    {
        if (!bounds.width || !bounds.height)
            return;
        if (native) {
            // Give the session loop a turn before waiting on a busy chain again.
            deferredPaint = !paint_native(nullptr).present;
            return;
        }
        const bool recovered = recovery.render([&](bool rebuild) {
            if (rebuild) {
                video.Reset();
                screen.Reset();
            }
            try {
                if (!screen) {
                    const auto props = D2D1::HwndRenderTargetProperties(window, bounds, D2D1_PRESENT_OPTIONS_IMMEDIATELY);
                    // An HWND target has no queryable D3D device. Switch to
                    // software on loss, and always use it for the end screen.
                    const auto type = rebuild || terminal() ? D2D1_RENDER_TARGET_TYPE_SOFTWARE : D2D1_RENDER_TARGET_TYPE_DEFAULT;
                    check_hresult(factory->CreateHwndRenderTarget(D2D1::RenderTargetProperties(type), props, &screen));
                } else if (screen->GetPixelSize() != bounds) {
                    check_hresult(screen->Resize(bounds));
                }
                const auto hr = draw(*screen.Get(), video);
                return FAILED(hr) ? panel_failure("panel_draw", hr) : RenderResult::drawn;
            } catch (const winrt::hresult_error& e) {
                return panel_failure("panel_target", e.code());
            }
        });
        if (recovered)
            startup::mark("panel_recovered");
    }

    HRESULT draw(ID2D1RenderTarget& target, ComPtr<ID2D1Bitmap>& bitmap)
    {
        const float dpi = static_cast<float>(GetDpiForWindow(window));
        target.SetDpi(dpi, dpi);
        target.SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        const auto [w, h] = target.GetSize();
        const float bottom = h - footer;
        const bool telemetry = host && h264;
        auto phase = status.phase;
        // Neither a local source image nor a successful signaling exchange proves media transport.
        if (phase == RtcPhase::live &&
            (!status.pair || !status.channel || !status.control || !status.frames || (!telemetry && !status.paused &&
                (native ? !native->hasImage : pixels.empty()))))
            phase = RtcPhase::connecting;
        const auto state = phase_label(phase);
        const bool active = phase == RtcPhase::connecting || phase == RtcPhase::live;
        const bool pair = active && status.pair;
        const bool open = active && status.channel;
        if (phase == RtcPhase::live && !telemetry && !native && !status.paused) {
            if (!bitmap) {
                const auto props = D2D1::BitmapProperties(
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
                check_hresult(target.CreateBitmap(D2D1::SizeU(width, height), props, &bitmap));
            }
            check_hresult(bitmap->CopyFromMemory(nullptr, pixels.data(), width * 4));
        }
        ComPtr<ID2D1SolidColorBrush> brush;
        check_hresult(target.CreateSolidColorBrush(ColorF(ink), &brush));
        const auto paint = [&](Color color) {
            brush->SetColor(ColorF(color));
            return brush.Get();
        };
        const auto text = [&](float x, float end, float y, Text s, Font font, Color color,
                              DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
            fonts[font]->SetTextAlignment(align);
            const auto area = font == detail ? RectF(x, y, end, bottom - 8) : RectF(x, y - 17, end, y + 17);
            target.DrawText(s.data(), static_cast<UINT32>(s.size()), fonts[font].Get(),
                            area, paint(color), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        };
        const auto box = [&](float x, float y, float right, float end, Color color) {
            target.FillRectangle(RectF(x, y, right, end), paint(color));
        };
        const auto dot = [&](float x, float y, float r, Color color) {
            target.FillEllipse(D2D1::Ellipse(Point2F(x, y), r, r), paint(color));
        };

        target.BeginDraw();
        target.Clear(ColorF(field));
        if (phase == RtcPhase::live && telemetry) {
            const float cy = (header + bottom) * .5f - (gpuFps ? 20 : 0);
            const float margin = w * .075f;
            text(margin, w, cy - 104, gpuFps == 60 ? L"发送端  /  H.264 High 4.2" : L"发送端  /  H.264 High 4.0", title, ink);
            const auto cap = status.budget_bps % 1'000'000 ?
                std::format(L"码率上限  {:.3f} Mbps", status.budget_bps / 1e6) :
                std::format(L"码率上限  {} Mbps", status.budget_bps / 1'000'000);
            text(margin, w - margin, cy - 104, cap, value, blue, DWRITE_TEXT_ALIGNMENT_TRAILING);
            const auto source = status.replay ? L"文档回放" : gpuFps ? L"WGC" : L"D3D11";
            text(margin, w, cy - 69, std::format(L"{}  →  NV12  →  NVENC  →  WebRTC", source), value, muted);
            if (status.ai != roi::Status::absent) {
                const bool unavailable = status.ai == roi::Status::unavailable;
                const auto note = unavailable ? (status.paused ? L"文字增强不可用 · 视频已暂停" : L"文字增强不可用 · 普通视频可用") :
                                  status.ai == roi::Status::on ? L"F7   文字增强 · 已启用" :
                                  status.ai == roi::Status::observing ? L"F7   文字增强 · 仅推理" :
                                  status.ai == roi::Status::off ? L"F7   文字增强 · 已关" :
                                  status.ai == roi::Status::fallback ? L"F7   文字增强 · 回退" : L"F7   文字增强 · 等待";
                text(margin, w - margin, cy - 69, note, value, status.ai == roi::Status::on ? mint :
                     unavailable || status.ai == roi::Status::fallback ? amber : muted, DWRITE_TEXT_ALIGNMENT_TRAILING);
            }
            const auto metric = [&](float left, Text name, Text numberText, Color color) {
                const float right = left + (w - margin * 2) / 4 - 10;
                box(left, cy - 28, right, cy + 58, bar);
                text(left + 14, right, cy - 4, name, label, muted);
                text(left + 14, right, cy + 30, numberText, number, color);
            };
            const float column = (w - margin * 2) / 4;
            metric(margin, L"编码目标", std::format(L"{:.2f} Mbps", status.paused ? 0.0 : status.applied_bps / 1e6), mint);
            metric(margin + column, L"编码完成", std::to_wstring(status.encoded), ink);
            metric(margin + column * 2, L"IDR 关键帧", std::to_wstring(status.idrs), blue);
            metric(margin + column * 3, L"转为 I420", std::to_wstring(status.readbacks), status.readbacks ? amber : mint);
            text(margin, w, cy + 84, status.replay ? L"自动回放中，请勿切换码率或文字增强" :
                 L"1 / 2 / 3   切换 8 / 2 / 4 Mbps      R   请求关键帧      空格   暂停或恢复", value, muted);
            if (gpuFps && !status.paused) {
                const float y = cy + 128;
                const Color accent = status.epoch ? amber : mint;
                grantButton = RectF(margin, y - 17, margin + 148, y + 17);
                target.FillRectangle(grantButton, paint(accent));
                text(margin, margin + 148, y, status.epoch ? L"F8   撤销控制" : L"F8   允许控制", value, bar, DWRITE_TEXT_ALIGNMENT_CENTER);
                text(margin + 168, w - margin - 92, y, status.epoch ?
                     std::format(L"画布响应 #{}   ·   按键 {}   ·   {}", status.response, status.keys, status.dragging ? L"拖动中" : L"已松开") :
                     L"仅允许操作测试画布", value, status.epoch ? ink : muted);
                text(margin, w - margin, y, L"Esc   立即退出", label, muted, DWRITE_TEXT_ALIGNMENT_TRAILING);
            }
        } else if (phase == RtcPhase::live && !status.paused) {
            const auto area = fit_video(w, h);
            target.DrawBitmap(bitmap.Get(), RectF(area.left, area.top, area.right, area.bottom));
        } else {
            const float cx = w / 2, cy = (header + bottom) / 2;
            for (float x : {cx - 48, cx + 48}) {
                target.DrawRoundedRectangle(D2D1::RoundedRect(RectF(x - 19, cy - 53, x + 19, cy - 29), 3, 3),
                                            paint(line), 2);
                box(x - 1, cy - 28, x + 1, cy - 23, line);
                box(x - 9, cy - 24, x + 9, cy - 22, line);
                if ((x < cx) == host)
                    box(x - 12, cy - 46, x + 12, cy - 36, state.color);
            }
            for (float x : {cx - 13, cx, cx + 13})
                dot(x, cy - 41, 2.5f, state.color);
            text(16, w - 16, cy + 9, status.paused ? L"视频已暂停" : state.message, title, ink, DWRITE_TEXT_ALIGNMENT_CENTER);
            Text note = status.reason;
            if (phase == RtcPhase::waiting)
                note = L"请在本机启动另一端，使用相同的会话名。";
            else if (status.paused)
                note = L"等待 Host 恢复发送";
            else if (active)
                note = !pair ? L"正在验证 ICE 候选对" : !open ? L"正在打开控制通道" :
                       !status.control ? L"等待控制应答" : L"等待视频首帧";
            else if (note.empty())
                note = L"按 Esc 关闭窗口";
            text(28, w - 28, cy + 36, note, detail, muted, DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        box(0, 0, w, header, bar);
        for (int i = 0; i < 4; ++i) {
            const float x = 22 + i * 7.f, y = i % 2 ? 28.f : 32.f;
            const float r = i == 1 || i == 2 ? 11.f : 6.f;
            box(x, y - r, x + 4, y + r, mint);
        }
        text(61, 148, 30, host ? L"Host" : L"Viewer", title, ink);
        box(158, 19, 159, 41, line);
        const Text mode = h264 ? (host ? L"WebRTC  /  H.264 NVENC  /  1080p30" : L"WebRTC  /  H.264 软件解码  /  1080p30")
                               : (host ? L"WebRTC    /    VP8 软件编码    /    720p30" : L"WebRTC    /    VP8 软件解码    /    720p30");
        if (gpuFps)
            text(179, w - 150, 30, std::format(L"WebRTC  /  H.264 {}  /  1080p{}",
                 host ? L"NVENC" : L"D3D11VA", gpuFps), value, muted);
        else
            text(179, w - 150, 30, mode, value, muted);
        dot(w - (phase == RtcPhase::live ? (status.epoch ? 98 : 122) : phase == RtcPhase::disconnected ? 82 : 97), 30, 4, state.color);
        text(w - 136, w - 22, 30, status.paused ? L"已暂停" : state.name, value, status.paused ? amber : state.color, DWRITE_TEXT_ALIGNMENT_TRAILING);

        box(0, bottom, w, h, bar);
        box(0, bottom, w, bottom + 1, line);
        const float a = w * .30f, b = w * .60f, c = w * .80f;
        for (float x : {a, b, c})
            box(x, bottom + 19, x + 1, h - 19, line);
        text(21, a - 6, h - 54, pair ? L"ICE 候选对 · host ↔ host" : L"ICE 候选对", label, muted);
        text(21, a - 6, h - 28, pair ? L"UDP  127.0.0.1" : active ? L"验证中" : L"—",
             pair ? number : value, pair ? mint : muted);
        text(a + 20, b - 6, h - 54, gpuFps ? (w < 745 ? L"control / motion" : L"DataChannel · control / motion") : L"DataChannel · control", label, muted);
        Text response = active ? L"建立中" : L"未连接";
        if (open)
            response = host ? L"已打开 · 等待 ping" : L"已打开 · 等待 pong";
        if (open && status.control)
            response = host ? L"已打开 · 已发 pong" : L"已打开 · 已收 pong";
        if (gpuFps && phase == RtcPhase::live && !host && !status.paused)
            response = status.epoch ? L"点击、拖动或键入" : L"等待 Host 按 F8 授权";
        text(a + 20, b - 6, h - 28, response, value, open && status.control ? mint : muted);
        text(b + 20, c - 6, h - 54, host ? L"提交帧数" : L"接收帧数", label, muted);
        text(b + 20, c - 6, h - 28, std::to_wstring(status.frames), number, ink);
        const bool timing = !host && status.epoch;
        text(c + 20, w - 6, h - 54, timing ? L"最近响应" : host ? L"首次提交" : L"首帧到达", label, muted);
        const auto ms = timing ? status.latency_ms : status.first_ms;
        text(c + 20, w - 6, h - 28, ms ? std::format(L"{} ms", ms) : L"—", number, ink);
        return target.EndDraw();
    }
};

RtcPanel::RtcPanel(bool host, bool h264, unsigned gpuFps) : impl_(std::make_unique<Impl>(host, h264, gpuFps)) {}
RtcPanel::~RtcPanel() = default;

// The diagnostic window outlives a failed GPU initialization and can paint
// the terminal state in software even if there was never a swap chain.
void RtcPanel::show()
{
    if (impl_->gpuFps && !impl_->host) {
        Device gpu;
        try {
            if (startup::test("viewer_init")) {
                startup::mark("test_viewer_init");
                throw std::runtime_error("Simulated device creation failure");
            }
            gpu = create_device();
            startup::device("device_created", gpu.device.Get());
            impl_->native = std::make_unique<NativePanel>(gpu, impl_->window);
        } catch (const winrt::hresult_error& e) {
            startup::failure("viewer_panel_init", e.code(), gpu.device.Get());
            throw RenderFailure(display_device_lost(e.code(), gpu.device.Get()) ?
                                "device_lost" : "viewer_initialization");
        } catch (const std::exception&) {
            startup::mark("viewer_init_failed");
            throw RenderFailure("viewer_initialization");
        }
    }
    ShowWindow(impl_->window, SW_SHOWNOACTIVATE);
}

bool RtcPanel::pump()
{
    if (std::exchange(impl_->deferredPaint, false))
        InvalidateRect(impl_->window, nullptr, FALSE);
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT)
            return false;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (impl_->paintError)
        std::rethrow_exception(impl_->paintError);
    return !impl_->closed;
}

const Device* RtcPanel::native_device() const
{
    return impl_->native ? &impl_->native->gpu : nullptr;
}

RtcPanel::Presentation RtcPanel::present_native(ID3D11Texture2D* texture)
{
    if (!impl_->native)
        return {};
    if (IsIconic(impl_->window))
        return {.minimized = true};
    auto result = impl_->paint_native(texture);
    if (result.present) {
        impl_->deferredPaint = false;
        ValidateRect(impl_->window, nullptr);
    }
    return result;
}

ViewerInput& RtcPanel::input() { return impl_->controls.input; }

unsigned RtcPanel::take_key() { return std::exchange(impl_->command, 0); }

void RtcPanel::image(const std::uint8_t* bgra)
{
    if (impl_->terminal())
        return;
    impl_->pixels.assign(bgra, bgra + impl_->width * impl_->height * 4);
    InvalidateRect(impl_->window, nullptr, FALSE);
}

void RtcPanel::update(const RtcStatus& status)
{
    impl_->controls.release_if_idle(impl_->window);
    if (impl_->status == status)
        return;
    const bool changed = impl_->status.phase != status.phase || impl_->status.paused != status.paused ||
                         impl_->status.epoch != status.epoch;
    impl_->status = status;
    if (impl_->terminal()) {
        // Session teardown has drained the decoder. Drop even the panel's
        // private image and swap chain before any queued paint or snapshot.
        impl_->native.reset();
        impl_->video.Reset();
        impl_->screen.Reset();
        impl_->recovery = {};
        impl_->paintError = nullptr;
        impl_->deferredPaint = false;
        impl_->command = 0;
    }
    if (changed)
        impl_->set_title();
    if (impl_->terminal() && !impl_->closed && !IsWindowVisible(impl_->window))
        ShowWindow(impl_->window, SW_SHOWNOACTIVATE);
    if (status.paused || status.phase == RtcPhase::waiting || impl_->terminal()) {
        impl_->pixels.clear();
        if (impl_->native)
            impl_->native->hasImage = false;
    }
    if (!impl_->native || changed)
        InvalidateRect(impl_->window, nullptr, FALSE);
}

void RtcPanel::snapshot(const std::filesystem::path& file)
{
    if (impl_->native) {
        if (!impl_->paint_native(nullptr, &file).present)
            throw std::runtime_error("Snapshot could not acquire the swap chain");
        return;
    }
    // Render the same client area offscreen, including when another window covers it.
    const auto bounds = impl_->bounds;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmap> surface;
    ComPtr<ID2D1RenderTarget> target;
    ComPtr<ID2D1Bitmap> video;
    check_hresult(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)));
    check_hresult(wic->CreateBitmap(bounds.width, bounds.height, GUID_WICPixelFormat32bppPBGRA,
                                    WICBitmapCacheOnLoad, &surface));
    const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE);
    check_hresult(impl_->factory->CreateWicBitmapRenderTarget(surface.Get(), props, &target));
    check_hresult(impl_->draw(*target.Get(), video));
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    check_hresult(wic->CreateStream(&stream));
    check_hresult(stream->InitializeFromFilename(file.c_str(), GENERIC_WRITE));
    check_hresult(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder));
    check_hresult(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache));
    check_hresult(encoder->CreateNewFrame(&frame, nullptr));
    check_hresult(frame->Initialize(nullptr));
    check_hresult(frame->WriteSource(surface.Get(), nullptr));
    check_hresult(frame->Commit());
    check_hresult(encoder->Commit());
}

} // namespace flux
