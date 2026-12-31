#include "window_capture.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <d3d11_4.h>
#include <chrono>

namespace flux {
using namespace winrt::Windows::Graphics;
using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;
using winrt::check_hresult;
using Microsoft::WRL::ComPtr;

namespace {
constexpr auto format = winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized;
constexpr int buffers = 2;
}

struct WindowCapture::State {
    Device gpu;
    IDirect3DDevice runtimeDevice{nullptr};
    Direct3D11CaptureFramePool pool{nullptr};
    GraphicsCaptureSession session{nullptr};
    winrt::event_token token{};
    std::shared_ptr<winrt::handle> event;
    SizeInt32 size{};
    ComPtr<ID3D11Texture2D> owned;
    Micros timestamp = 0;

    ~State() noexcept
    {
        if (pool && token.value)
            pool.FrameArrived(token);
        // Device removal can also make Close fail. Always attempt both releases.
        const auto close = [](const auto& item) noexcept {
            try {
                if (item)
                    item.Close();
            } catch (...) {
                OutputDebugStringW(L"FluxStream: WGC cleanup failed.\n");
            }
        };
        close(session);
        close(pool);
    }
};

bool WindowCapture::supported()
{
    return GraphicsCaptureSession::IsSupported();
}

WindowCapture::WindowCapture(const Device& gpu, HWND window, [[maybe_unused]] unsigned fps) : state_(std::make_unique<State>())
{
    auto& s = *state_;
    s.gpu = gpu;
    ComPtr<ID3D11Multithread> guard;
    check_hresult(gpu.context.As(&guard));
    guard->SetMultithreadProtected(TRUE);
    ComPtr<IDXGIDevice> dxgi;
    check_hresult(gpu.device.As(&dxgi));
    check_hresult(CreateDirect3D11DeviceFromDXGIDevice(
        dxgi.Get(), reinterpret_cast<IInspectable**>(winrt::put_abi(s.runtimeDevice))));

    const auto interop = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    GraphicsCaptureItem item{nullptr};
    check_hresult(interop->CreateForWindow(window, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item)));
    s.size = item.Size();
    s.pool = Direct3D11CaptureFramePool::CreateFreeThreaded(s.runtimeDevice, format, buffers, s.size);
    s.event = std::make_shared<winrt::handle>(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!*s.event)
        winrt::throw_last_error();
    s.token = s.pool.FrameArrived([event = s.event](auto&&, auto&&) { SetEvent(event->get()); });
    s.session = s.pool.CreateCaptureSession(item);
    s.session.IsCursorCaptureEnabled(false);
#if defined(NTDDI_WIN11_GE)
    // The default capture interval can quantize 60 fps to every other
    // refresh (50 fps at 100 Hz). Keep pacing in the source scheduler.
    if (fps > 30) {
        if (auto timing = s.session.try_as<IGraphicsCaptureSession5>())
            timing.MinUpdateInterval(std::chrono::milliseconds(1));
    }
#endif
    s.session.StartCapture();
}

WindowCapture::~WindowCapture() = default;

HANDLE WindowCapture::ready() const { return state_->event->get(); }
ID3D11Texture2D* WindowCapture::texture() const { return state_->owned.Get(); }
Micros WindowCapture::timestamp() const { return state_->timestamp; }

void WindowCapture::reset(UINT width, UINT height)
{
    auto& s = *state_;
    s.owned.Reset();
    s.size = {static_cast<int>(width), static_cast<int>(height)};
    s.pool.Recreate(s.runtimeDevice, format, buffers, s.size);
}

bool WindowCapture::acquire(UINT width, UINT height)
{
    auto& s = *state_;
    auto frame = s.pool.TryGetNextFrame();
    if (!frame)
        return false;
    if (auto newer = s.pool.TryGetNextFrame())
        frame = std::move(newer);

    const auto size = frame.ContentSize();
    if (size.Width <= 0 || size.Height <= 0)
        return false;
    if (width != static_cast<UINT>(size.Width) || height != static_cast<UINT>(size.Height))
        return false;
    if (size.Width != s.size.Width || size.Height != s.size.Height) {
        // The transition surface can contain cropped or undefined pixels.
        frame.Close();
        reset(width, height);
        return false;
    }

    using Access = ::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;
    const auto access = frame.Surface().as<Access>();
    ComPtr<ID3D11Texture2D> borrowed;
    check_hresult(access->GetInterface(IID_PPV_ARGS(&borrowed)));
    if (!s.owned) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        check_hresult(s.gpu.device->CreateTexture2D(&desc, nullptr, &s.owned));
    }
    s.timestamp = frame.SystemRelativeTime().count() / 10;
    s.gpu.context->CopyResource(s.owned.Get(), borrowed.Get());
    // The borrowed surface and frame are returned here, after scheduling the copy.
    return true;
}

} // namespace flux
