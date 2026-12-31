#pragma once

#include "capture/device.h"
#include "capture/frame_id.h"
#include <filesystem>

namespace flux {

// The standalone preview checks transitions. The streaming Host also reads
// the strip to identify captured frames. Full snapshots are test-only.
class Readback {
public:
    explicit Readback(const Device& gpu);
    MarkerSample marker(ID3D11Texture2D* frame, unsigned left = 0);
    void save_preview(IDXGISurface* surface, const std::filesystem::path& path);

private:
    Device gpu_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> strip_;
};

} // namespace flux
