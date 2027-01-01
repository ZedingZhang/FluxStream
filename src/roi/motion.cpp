#include "motion.h"
#include "session/startup.h"

namespace flux::roi {

void Motion::sample(ID3D11Device* device, ID3D11Texture2D* bgra) noexcept
{
    if (failed_)
        return;
    try {
        if (!samples_) {
            shader_.init(device, R"(
                Texture2D<float4> frame : register(t0);
                RWTexture2D<unorm float> dst : register(u0);
                [numthreads(8,6,1)]
                void main(uint3 id : SV_DispatchThreadID) {
                    float3 rgb = frame[id.xy * 60 + 30].rgb;
                    dst[id.xy] = dot(rgb, float3(0.2126, 0.7152, 0.0722));
                })");
            samples_ = texture(device, 32, 18, DXGI_FORMAT_R8_UNORM, D3D11_BIND_UNORDERED_ACCESS);
            staging_ = texture(device, 32, 18, DXGI_FORMAT_R8_UNORM, 0);
            check(device->CreateUnorderedAccessView(samples_.Get(), nullptr, &target_), "motion_target");
        }
        if (bgra != current_.Get()) {
            check(device->CreateShaderResourceView(bgra, nullptr, source_.ReleaseAndGetAddressOf()), "motion_source");
            current_ = bgra;
        }
        shader_.run(source_.Get(), target_.Get(), 4, 3);
        shader_.context->CopyResource(staging_.Get(), samples_.Get());
    } catch (const ShaderError& error) {
        startup::failure(error.what(), error.hr, device);
        startup::mark("ai_failed", "motion");
        failed_ = true;
    } catch (...) {
        startup::mark("ai_failed", "motion");
        failed_ = true;
    }
}

View Motion::read(unsigned layout) const
{
    View result{layout};
    D3D11_MAPPED_SUBRESOURCE data{};
    result.unavailable = failed_ || mapError_;
    if (result.unavailable || !staging_)
        return result;
    const auto hr = shader_.context->Map(staging_.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &data);
    if (FAILED(hr)) {
        if (hr != DXGI_ERROR_WAS_STILL_DRAWING && !mapError_) {
            mapError_ = result.unavailable = true;
            startup::mark("ai_failed", "motion");
            ComPtr<ID3D11Device> device;
            staging_->GetDevice(&device);
            startup::failure("motion_map", hr, device.Get());
        }
        return result;
    }
    auto row = static_cast<const unsigned char*>(data.pData);
    for (unsigned y = 0; y < 18; ++y, row += data.RowPitch)
        std::memcpy(result.luma.data() + y * 32, row, 32);
    shader_.context->Unmap(staging_.Get(), 0);
    result.valid = true;
    return result;
}

} // namespace flux::roi
