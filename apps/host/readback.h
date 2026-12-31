#pragma once

#include "capture/device.h"
#include "capture/frame_id.h"
#include <filesystem>

namespace flux {

// The interactive preview reads the strip only until the first valid frame
// at startup, after resize or on restore. Full snapshots are test-only.
class Readback {
public:
    explicit Readback(const Device& gpu);
    MarkerSample marker(ID3D11Texture2D* frame);
    void save_preview(IDXGISurface* surface, const std::filesystem::path& path);

private:
    Device gpu_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> strip_;
};

} // namespace flux
