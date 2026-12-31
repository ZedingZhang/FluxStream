#include "readback.h"

#include <wincodec.h>
#include <winrt/base.h>
#include <cstring>
#include <vector>

namespace flux {
using Microsoft::WRL::ComPtr;
using winrt::check_hresult;

namespace {
ComPtr<ID3D11Texture2D> staging(const Device& gpu, UINT width, UINT height)
{
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> copy;
    check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, &copy));
    return copy;
}

struct Mapped {
    ID3D11DeviceContext* context;
    ID3D11Texture2D* texture;
    D3D11_MAPPED_SUBRESOURCE view{};

    Mapped(const Device& gpu, ID3D11Texture2D* input) : context(gpu.context.Get()), texture(input)
    {
        check_hresult(context->Map(texture, 0, D3D11_MAP_READ, 0, &view));
    }
    ~Mapped() { context->Unmap(texture, 0); }
};
} // namespace

Readback::Readback(const Device& gpu) : gpu_(gpu), strip_(staging(gpu, strip_width, strip_height)) {}

MarkerSample Readback::marker(ID3D11Texture2D* frame)
{
    const D3D11_BOX box{0, 0, 0, strip_width, strip_height, 1};
    gpu_.context->CopySubresourceRegion(strip_.Get(), 0, 0, 0, 0, frame, 0, &box);
    const Mapped mapped(gpu_, strip_.Get());
    return sample_marker(static_cast<const BYTE*>(mapped.view.pData), mapped.view.RowPitch);
}

void Readback::save_preview(IDXGISurface* surface, const std::filesystem::path& path)
{
    ComPtr<ID3D11Texture2D> buffer;
    check_hresult(surface->QueryInterface(IID_PPV_ARGS(&buffer)));
    D3D11_TEXTURE2D_DESC desc{};
    buffer->GetDesc(&desc);
    auto copy = staging(gpu_, desc.Width, desc.Height);
    gpu_.context->CopyResource(copy.Get(), buffer.Get());

    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    check_hresult(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)));
    check_hresult(factory->CreateStream(&stream));
    check_hresult(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE));
    check_hresult(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder));
    check_hresult(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache));
    check_hresult(encoder->CreateNewFrame(&frame, nullptr));
    check_hresult(frame->Initialize(nullptr));
    check_hresult(frame->SetSize(desc.Width, desc.Height));
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    check_hresult(frame->SetPixelFormat(&format));
    if (format != GUID_WICPixelFormat32bppBGRA)
        throw std::runtime_error("PNG encoder rejected BGRA");
    const Mapped mapped(gpu_, copy.Get());
    const auto bytes = static_cast<const BYTE*>(mapped.view.pData);
    std::vector<BYTE> pixels(desc.Width * 4 * desc.Height);
    for (UINT y = 0; y < desc.Height; ++y)
        std::memcpy(pixels.data() + y * desc.Width * 4, bytes + y * mapped.view.RowPitch, desc.Width * 4);
    for (size_t i = 3; i < pixels.size(); i += 4)
        pixels[i] = 255;
    check_hresult(frame->WritePixels(desc.Height, desc.Width * 4, static_cast<UINT>(pixels.size()), pixels.data()));
    check_hresult(frame->Commit());
    check_hresult(encoder->Commit());
}

} // namespace flux
