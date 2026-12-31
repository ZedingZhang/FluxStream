#pragma once

#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>
#include <memory>

namespace flux {

struct ReadTotals {
    std::uint64_t frames = 0, frameBytes = 0, markers = 0, markerBytes = 0;

    ReadTotals since(const ReadTotals& start) const
    {
        return {frames - start.frames, frameBytes - start.frameBytes,
                markers - start.markers, markerBytes - start.markerBytes};
    }
};

struct Device {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    // All copies refer to the same immediate context, used on its owner thread.
    std::shared_ptr<ReadTotals> reads = std::make_shared<ReadTotals>();
};

enum class ReadArea { BgraFrame, Marker, LumaPlane, Nv12Frame };

class MappedRead {
public:
    MappedRead(const Device& gpu, ID3D11Texture2D* input, ReadArea area);
    ~MappedRead() { context_->Unmap(texture_, 0); }
    MappedRead(const MappedRead&) = delete;
    MappedRead& operator=(const MappedRead&) = delete;
    D3D11_MAPPED_SUBRESOURCE view{};

private:
    ID3D11DeviceContext* context_;
    ID3D11Texture2D* texture_;
};

Device create_device();
void print_diagnostics(const Device& gpu, bool wgc_supported);

} // namespace flux
