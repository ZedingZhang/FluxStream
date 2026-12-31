#pragma once

#include "session/input.h"

#include <windows.h>
#include <windowsx.h>

namespace flux {

// Handle only messages delivered to the Viewer window. Mouse capture is
// local to a drag so releasing outside the content cannot strand a button.
class CanvasControls {
public:
    ViewerInput input;

    void release_if_idle(HWND window)
    {
        if (captured_ && !input.dragging()) {
            captured_ = false;
            if (GetCapture() == window)
                ReleaseCapture();
        }
    }

    void handle(HWND window, UINT message, WPARAM key, LPARAM data)
    {
        switch (message) {
        case WM_SETFOCUS:
            focused_ = true;
            return;
        case WM_KILLFOCUS:
            focused_ = false;
            [[fallthrough]];
        case WM_CANCELMODE:
        case WM_ENTERSIZEMOVE:
        case WM_SIZE:
        case WM_DPICHANGED:
            input.clear(now_us());
            release_if_idle(window);
            return;
        case WM_CAPTURECHANGED:
            if (captured_ && input.dragging())
                input.clear(now_us());
            captured_ = false;
            return;
        }
        if (!focused_ || !input.epoch())
            return;
        switch (message) {
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_MOUSEWHEEL:
            pointer(window, message, key, data);
            break;
        case WM_CHAR:
            if (key <= 0xffff)
                input.push(Action::text, now_us(), {}, static_cast<unsigned>(key));
            break;
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYUP:
            if (key < 256 && key != VK_ESCAPE && key != VK_F9 &&
                (message != WM_KEYDOWN || !(data & (1 << 30))))
                input.push(message == WM_KEYDOWN ? Action::key_down : Action::key_up,
                           now_us(), {}, static_cast<unsigned>(key));
            break;
        }
        release_if_idle(window);
    }

private:
    void pointer(HWND window, UINT message, WPARAM key, LPARAM data)
    {
        const auto now = now_us();
        POINT where{GET_X_LPARAM(data), GET_Y_LPARAM(data)};
        if (message == WM_MOUSEWHEEL && !ScreenToClient(window, &where))
            return;
        RECT bounds{};
        const auto dpi = GetDpiForWindow(window);
        if (!dpi || !GetClientRect(window, &bounds))
            return;
        const auto area = fit_video(bounds.right * 96.f / dpi, bounds.bottom * 96.f / dpi);
        const auto point = area.map(where.x, where.y, dpi);
        if (!point) {
            if (message == WM_LBUTTONUP && input.dragging())
                input.clear(now);
            return;
        }
        if (message == WM_LBUTTONDOWN) {
            input.push(Action::down, now, *point);
            if (input.dragging() && GetFocus() == window) {
                SetCapture(window);
                captured_ = GetCapture() == window;
            }
        } else if (message == WM_LBUTTONUP) {
            input.push(Action::up, now, *point);
        } else if (message == WM_MOUSEWHEEL) {
            input.wheel(now, *point, GET_WHEEL_DELTA_WPARAM(key));
        } else {
            input.push(Action::move, now, *point);
        }
    }

    bool focused_ = false, captured_ = false;
};
} // namespace flux
