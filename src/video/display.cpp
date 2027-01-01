#include "display.h"

#include <winrt/base.h>
#include <algorithm>

namespace flux {
using Microsoft::WRL::ComPtr;
using winrt::check_hresult;

bool display_device_lost(HRESULT hr, ID3D11Device* gpu) noexcept
{
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR ||
           (gpu && gpu->GetDeviceRemovedReason() != S_OK);
}

SwapChain::SwapChain(const Device& gpu, HWND window, bool lowLatency)
{
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    check_hresult(gpu.device.As(&dxgi));
    check_hresult(dxgi->GetAdapter(&adapter));
    check_hresult(adapter->GetParent(IID_PPV_ARGS(&factory)));
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferCount = 2;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    if (lowLatency)
        desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    check_hresult(factory->CreateSwapChainForHwnd(gpu.device.Get(), window, &desc, nullptr, nullptr, &chain_));
    if (lowLatency) {
        ComPtr<IDXGISwapChain2> flip;
        check_hresult(chain_.As(&flip));
        check_hresult(flip->SetMaximumFrameLatency(1));
        ready_.attach(flip->GetFrameLatencyWaitableObject());
        if (!ready_)
            throw std::runtime_error("DXGI frame latency wait handle unavailable");
    }
    check_hresult(factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER));
    check_hresult(chain_->GetBuffer(0, IID_PPV_ARGS(&surface_)));
}

void SwapChain::resize(UINT width, UINT height)
{
    surface_.Reset();
    const UINT flags = ready_ ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0;
    check_hresult(chain_->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, flags));
    check_hresult(chain_->GetBuffer(0, IID_PPV_ARGS(&surface_)));
}

void SwapChain::present()
{
    check_hresult(chain_->Present(0, 0));
}

Preview::Preview(const Device& gpu, HWND window, bool lowLatency) : window_(window), output_(gpu, window, lowLatency)
{
    reset_context(gpu);
}

void Preview::reset_context(const Device& gpu)
{
    if (context_)
        context_->SetTarget(nullptr);
    context_.Reset();
    targetBound_ = false;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<ID2D1Device> device;
    check_hresult(gpu.device.As(&dxgi));
    check_hresult(D2D1CreateDevice(dxgi.Get(), nullptr, &device));
    check_hresult(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &context_));
    context_->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
}

ID2D1DeviceContext* Preview::prepare_target()
{
    RECT rect{};
    winrt::check_bool(GetClientRect(window_, &rect));
    const auto w = static_cast<UINT>(std::max(1L, rect.right));
    const auto h = static_cast<UINT>(std::max(1L, rect.bottom));
    const auto format = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE);
    if (w != width_ || h != height_) {
        context_->SetTarget(nullptr);
        targetBound_ = false;
        output_.resize(w, h);
        width_ = w;
        height_ = h;
    }
    // A new D2D context can bind the existing DXGI buffer. Do not resize
    // the swap chain merely because a target was lost during this turn.
    if (!targetBound_) {
        const auto props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, format);
        ComPtr<ID2D1Bitmap1> target;
        check_hresult(context_->CreateBitmapFromDxgiSurface(output_.surface(), &props, &target));
        context_->SetTarget(target.Get());
        targetBound_ = true;
    }

    return context_.Get();
}

void Preview::draw(ID3D11Texture2D* frame)
{
    prepare_target();
    const float w = float(width_), h = float(height_);
    const auto format = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE);
    ComPtr<IDXGISurface> surface;
    check_hresult(frame->QueryInterface(IID_PPV_ARGS(&surface)));
    const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, format);
    ComPtr<ID2D1Bitmap1> bitmap;
    check_hresult(context_->CreateBitmapFromDxgiSurface(surface.Get(), &props, &bitmap));
    const auto size = bitmap->GetPixelSize();
    const float scale = std::min(float(w) / size.width, float(h) / size.height);
    const float x = (w - size.width * scale) / 2;
    const float y = (h - size.height * scale) / 2;
    const auto dst = D2D1::RectF(x, y, w - x, h - y);
    context_->BeginDraw();
    context_->Clear(D2D1::ColorF(D2D1::ColorF::Black));
    context_->DrawBitmap(bitmap.Get(), dst, 1, D2D1_INTERPOLATION_MODE_LINEAR);
    check_hresult(context_->EndDraw());
}

} // namespace flux
