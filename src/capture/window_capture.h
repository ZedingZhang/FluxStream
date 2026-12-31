#pragma once

#include "device.h"
#include "timing.h"

#include <memory>

namespace flux {

// All D3D operations happen on the owner thread. WGC callbacks only wake the pump.
class WindowCapture {
public:
    static bool supported();
    WindowCapture(const Device& gpu, HWND window, unsigned fps = 30);
    ~WindowCapture();
    HANDLE ready() const;
    void reset(UINT width, UINT height);
    bool acquire(UINT width, UINT height);
    ID3D11Texture2D* texture() const;
    Micros timestamp() const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace flux
