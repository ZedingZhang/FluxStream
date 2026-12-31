#pragma once

#include <d3d11.h>
#include <wrl/client.h>

namespace flux {

struct Device {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
};

Device create_device();
void print_diagnostics(const Device& gpu, bool wgc_supported);

} // namespace flux
