#include "encode_lab.h"
#include "canvas.h"
#include "roi/qp_map.h"

#include <array>
#include <cstring>
#include <format>
#include <winrt/base.h>

namespace flux {
namespace {
using Microsoft::WRL::ComPtr;
using Path = std::filesystem::path;
using winrt::check_hresult;

constexpr unsigned width = 1920, height = 1080, frames = 120;
constexpr unsigned tileWidth = width / 2, tileHeight = height / 2;
constexpr PixelRect left{96, 192, 864, 864};
constexpr PixelRect right{left.left + 960, left.top, left.right + 960, left.bottom};
constexpr int delta = -5;

// Draw once per frame, then copy exactly the same pixels to both halves.
// The seam wraps vertically, so tiny text and lines move through each ROI.
class TwinCanvas {
public:
    TwinCanvas(const Device& gpu, unsigned seed)
        : gpu_(gpu), seed_(seed), tile_(bgra_surface(gpu, tileWidth, tileHeight)),
          image_(bgra_surface(gpu, width, height))
    {
        check_hresult(tile_.As(&surface_));
    }

    ID3D11Texture2D* draw(unsigned frame)
    {
        canvas_.render(surface_.Get(), frame, 0, seed_, false);
        const unsigned scroll = (frame - 1) * 3 % tileHeight;
        for (UINT y = 0; y < height;) {
            const UINT start = (y + scroll) % tileHeight;
            const UINT lines = std::min(height - y, tileHeight - start);
            const D3D11_BOX box{0, start, 0, tileWidth, start + lines, 1};
            for (UINT x : {0u, tileWidth})
                gpu_.context->CopySubresourceRegion(image_.Get(), 0, x, y, 0, tile_.Get(), 0, &box);
            y += lines;
        }
        return image_.Get();
    }

private:
    Device gpu_;
    unsigned seed_;
    ComPtr<ID3D11Texture2D> tile_, image_;
    ComPtr<IDXGISurface> surface_;
    Canvas canvas_;
};

// Independent reference pass. No CPU readback occurs inside any of the four encodes.
void write_reference(const Device& gpu, TwinCanvas& scene, const Path& directory)
{
    ColorConverter converter(gpu, width, height);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_NV12;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, &staging));
    std::ofstream y;
    y.exceptions(std::ios::badbit | std::ios::failbit);
    y.open(directory / "reference.y", std::ios::binary);
    std::vector<char> pixels(width * height);
    for (unsigned f = 1; f <= frames; ++f) {
        gpu.context->CopyResource(staging.Get(), converter.convert(scene.draw(f)));
        bool matched = true;
        {
            const MappedRead mapped(gpu, staging.Get(), ReadArea::LumaPlane);
            const auto data = static_cast<const char*>(mapped.view.pData);
            for (unsigned row = 0; row < height; ++row) {
                const auto line = data + row * mapped.view.RowPitch;
                matched &= std::memcmp(line, line + tileWidth, tileWidth) == 0;
                std::memcpy(pixels.data() + row * width, line, width);
            }
        }
        if (!matched)
            throw std::runtime_error("Uncompressed left and right luma differ");
        y.write(pixels.data(), pixels.size());
    }
    y.close();
}
} // namespace

void qp_check(const Device& gpu, const Path& directory, unsigned seed)
{
    TwinCanvas scene(gpu, seed);
    const auto initial = *gpu.reads;
    write_reference(gpu, scene, directory);
    const auto reference = gpu.reads->since(initial);
    QpMap map(width, height);
    std::ofstream manifest;
    manifest.exceptions(std::ios::badbit | std::ios::failbit);
    manifest.open(directory / "fixture.json");
    manifest << std::format(
        "{{\"width\":{},\"height\":{},\"frames\":{},\"seed\":{},\"delta\":{},\"blocks\":{},"
        "\"left_x\":{},\"right_x\":{},\"y\":{},\"roi_width\":{},\"roi_height\":{},"
        "\"reference_readbacks\":{},\"reference_y_bytes\":{}}}\n",
        width, height, frames, seed, delta, map.bytes().size(), left.left, right.left, left.top,
        left.right - left.left, left.bottom - left.top, reference.frames, reference.frameBytes);
    manifest.close();

    for (std::string_view mode : {"off", "zero", "left", "right"}) {
        const bool useMap = mode != "off";
        map.clear();
        if (mode == "left" || mode == "right")
            map.set(mode == "left" ? left : right, delta);
        const auto qp = useMap ? std::span<const std::int8_t>{map.bytes()} : std::span<const std::int8_t>{};
        EncodedStream stream(gpu, directory / mode, {width, height, 2'000'000, 30, useMap});
        for (unsigned f = 1; f <= frames; ++f) {
            auto image = scene.draw(f);
            stream.send(image, f, now_us(), f == 1, qp);
        }
        stream.finish();
    }
}

} // namespace flux
