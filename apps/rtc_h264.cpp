#include "rtc_h264.h"

#include <winrt/base.h>
#include <cstring>
#include <format>

namespace flux {

RtcH264::RtcH264(RtcDecoderFactory createDecoder, const std::filesystem::path& directory)
{
    if (createDecoder) {
        decoder_ = createDecoder();
        return;
    }
    gpu_ = create_device();
    // NvEncoder enables ID3D11Multithread protection before the producer starts.
    encoder_.emplace(gpu_, EncoderConfig{.width = FR_WIDTH, .height = FR_HEIGHT,
                                        .bitrate = bitrate_, .level = 40});
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = FR_WIDTH;
    desc.Height = FR_HEIGHT;
    desc.Format = DXGI_FORMAT_NV12;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    for (auto& slot : slots_)
        winrt::check_hresult(gpu_.device->CreateTexture2D(&desc, nullptr, &slot.texture));
    if (!directory.empty()) {
        timeline_.exceptions(std::ios::failbit | std::ios::badbit);
        timeline_.open(directory / "encoded.csv");
        timeline_ << "frame,rtp,source_us,submit_us,output_us,budget_bps,allocation_bps,target_bps,"
                     "bytes,in_use,request_key,force_idr,idr,reconfigured,qp\n";
        std::ofstream caps;
        caps.exceptions(std::ios::failbit | std::ios::badbit);
        caps.open(directory / "nvenc.json");
        caps << encoder_->capabilities_json();
    }
}

unsigned RtcH264::in_use() const
{
    unsigned count = 0;
    for (const auto& slot : slots_)
        count += slot.busy.load();
    return count;
}

bool RtcH264::submit(const FrApi& api, FrPeer* peer, ID3D11Texture2D* nv12, unsigned frame)
{
    for (unsigned i = 0; i < slots_.size(); ++i) {
        auto& slot = slots_[i];
        if (slot.busy.exchange(true))
            continue;
        gpu_.context->CopyResource(slot.texture.Get(), nv12);
        const FrTexture input{slot.texture.Get(), i, frame, now_us()};
        api.push_native(peer, &input);
        return true;
    }
    ++dropped_;
    return false;
}

void RtcH264::encode(const FrTexture& frame, const FrEncode& input, FrUnit& result)
{
    const bool changed = input.target_bps != bitrate_;
    if (changed) {
        encoder_->reconfigure(input.target_bps);
        bitrate_ = input.target_bps;
        ++changes_;
    }
    // One outstanding AU on the codec queue. The async completion worker
    // frees the NVENC mapping before another picture can reconfigure it.
    const auto occupied = in_use();
    encoder_->submit(static_cast<ID3D11Texture2D*>(frame.texture), frame.frame, input.force_idr != 0);
    auto unit = encoder_->receive(true);
    if (!unit || unit->frame != frame.frame || unit->bytes.size() > UINT32_MAX)
        throw std::runtime_error("Unexpected NVENC output");
    last_ = std::move(*unit);
    result = {last_.bytes.data(), static_cast<uint32_t>(last_.bytes.size()),
              last_.idr, static_cast<int>(last_.average_qp)};
    if (timeline_.is_open()) {
        timeline_ << std::format("{},{},{},{},{},{},{},{},{},{},{},{},{},{},{}\n",
            frame.frame, input.rtp, frame.source_us, last_.submit_us, last_.output_us, input.budget_bps,
            input.allocation_bps, bitrate_, result.size, occupied, input.request_key, input.force_idr,
            result.idr, int(changed), result.qp);
    }
}

void RtcH264::read(const FrTexture& frame, FrPlanes& out)
{
    // Compatibility path for WebRTC's ToI420. A normal NVENC run must never
    // enter it. Account for the full staging map, including chroma.
    std::lock_guard lock(readLock_);
    auto texture = static_cast<ID3D11Texture2D*>(frame.texture);
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    winrt::check_hresult(gpu_.device->CreateTexture2D(&desc, nullptr, &staging));
    gpu_.context->CopyResource(staging.Get(), texture);
    MappedRead map(gpu_, staging.Get(), ReadArea::Nv12Frame);
    auto row = static_cast<const uint8_t*>(map.view.pData);
    for (int y = 0; y < FR_HEIGHT; ++y, row += map.view.RowPitch)
        std::memcpy(out.y + y * out.stride_y, row, FR_WIDTH);
    for (int y = 0; y < FR_HEIGHT / 2; ++y, row += map.view.RowPitch) {
        for (int x = 0; x < FR_WIDTH / 2; ++x) {
            out.u[y * out.stride_u + x] = row[2 * x];
            out.v[y * out.stride_v + x] = row[2 * x + 1];
        }
    }
}

FrH264 RtcH264::callbacks()
{
    return {
        this,
        [](void* ctx, uint32_t slot) { static_cast<RtcH264*>(ctx)->slots_[slot].busy = false; },
        [](void* ctx, const FrTexture* frame, FrPlanes* out) -> int {
            try {
                static_cast<RtcH264*>(ctx)->read(*frame, *out);
                return 1;
            } catch (...) { return 0; }
        },
        [](void* ctx, const FrTexture* frame, const FrEncode* input, FrUnit* out) -> int {
            try {
                auto& self = *static_cast<RtcH264*>(ctx);
                if (!self.encoder_)
                    return 0;
                self.encode(*frame, *input, *out);
                return 1;
            } catch (const std::ios_base::failure&) {
                return FR_REPORT_IO;
            } catch (...) { return 0; }
        },
        [](void* ctx, const uint8_t* data, uint32_t size, uint32_t rtp, FrPlanes* out) -> int {
            try {
                auto& self = *static_cast<RtcH264*>(ctx);
                if (!self.decoder_)
                    return 0;
                self.decoder_->decode({data, size}, rtp, out->y, out->stride_y,
                                     out->u, out->stride_u, out->v, out->stride_v);
                return 1;
            } catch (...) { return 0; }
        }
    };
}

} // namespace flux
