#pragma once

#include "capture/device.h"

#include <d2d1_1.h>
#include <dxgi1_3.h>
#include <winrt/base.h>

namespace flux {

bool display_device_lost(HRESULT hr, ID3D11Device* gpu) noexcept;

class SwapChain {
public:
    SwapChain(const Device& gpu, HWND window, bool lowLatency = false);
    void resize(UINT width, UINT height);
    IDXGISurface* surface() const { return surface_.Get(); }
    void present();
    HANDLE ready() const { return ready_.get(); }

private:
    Microsoft::WRL::ComPtr<IDXGISwapChain1> chain_;
    Microsoft::WRL::ComPtr<IDXGISurface> surface_;
    winrt::handle ready_;
};

class Preview {
public:
    Preview(const Device& gpu, HWND window, bool lowLatency = false);
    HANDLE ready() const { return output_.ready(); }
    void reset_context(const Device& gpu);
    ID2D1DeviceContext* prepare_target();
    void draw(ID3D11Texture2D* frame);
    IDXGISurface* surface() const { return output_.surface(); }
    void present() { output_.present(); }

private:
    HWND window_;
    SwapChain output_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> context_;
    UINT width_ = 0;
    UINT height_ = 0;
    bool targetBound_ = false;
};

} // namespace flux
