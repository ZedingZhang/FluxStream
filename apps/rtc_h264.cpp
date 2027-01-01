#include "rtc_h264.h"
#include "session/startup.h"

#include <winrt/base.h>
#include <cstring>
#include <format>

namespace flux {

RtcH264::RtcH264(const std::filesystem::path& directory, unsigned fps, bool hardware,
                 const AiOptions& options)
    : fps_(fps), hardware_(hardware)
{
    gpu_ = create_device();
    startup::device("device_created", gpu_.device.Get());
    ai_.configure(options.plan, directory, options.mode);
    EncoderConfig config{.width = FR_WIDTH, .height = FR_HEIGHT, .bitrate = bitrate_, .fps = fps_,
                         .qpMap = ai_.qp_map_enabled(), .level = fps_ == 60 ? 42u : 40u,
                         .vbvFrames = options.vbvFrames};
    try {
        encoder_.emplace(gpu_, config);
    } catch (const QpMapRejected&) {
        // Do not retry a lost device or an unrelated initialization failure.
        winrt::check_hresult(gpu_.device->GetDeviceRemovedReason());
        ai_.unsupported();
        config.qpMap = false;
        encoder_.emplace(gpu_, config);
    }
    // Allocate the optional worker here, off the codec queue. It only
    // starts loading once NVENC has returned the first ordinary frame.
    ai_.prepare_loader(gpu_.device.Get(), options.plan);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = FR_WIDTH;
    desc.Height = FR_HEIGHT;
    desc.Format = DXGI_FORMAT_NV12;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    for (auto& slot : slots_) {
        const auto result = gpu_.device->CreateTexture2D(&desc, nullptr, &slot.texture);
        if (FAILED(result)) {
            startup::failure("encoder_texture", result, gpu_.device.Get());
            winrt::throw_hresult(result);
        }
    }
    if (!directory.empty()) {
        timeline_.exceptions(std::ios::failbit | std::ios::badbit);
        if (options.record && ai_.qp_map_enabled()) {
            bitstream_.exceptions(std::ios::failbit | std::ios::badbit);
            maps_.exceptions(std::ios::failbit | std::ios::badbit);
            bitstream_.open(directory / "ai.h264", std::ios::binary);
            maps_.open(directory / "ai.qp", std::ios::binary);
        }
        timeline_.open(directory / "encoded.csv");
        timeline_ << "frame,rtp,source_us,submit_us,output_us,budget_bps,allocation_bps,target_bps,"
                     "bytes,in_use,request_key,force_idr,idr,reconfigured,qp";
        if (hardware_)
            timeline_ << ",draw_us,wgc_us,capture_us";
        timeline_ << '\n';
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

bool RtcH264::submit(const FrApi& api, FrPeer* peer, ID3D11Texture2D* nv12, unsigned frame, CaptureTime stamp)
{
    for (unsigned i = 0; i < slots_.size(); ++i) {
        auto& slot = slots_[i];
        if (slot.busy.exchange(true))
            continue;
        gpu_.context->CopyResource(slot.texture.Get(), nv12);
        slot.stamp = stamp;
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
    auto image = static_cast<ID3D11Texture2D*>(frame.texture);
    const auto& stamp = slots_[frame.slot].stamp;
    const auto qp = ai_.select(image, {frame.frame, stamp.capture, stamp.view});
    encoder_->submit(image, frame.frame, input.force_idr != 0, qp);
    auto unit = encoder_->receive(true);
    if (!unit || unit->frame != frame.frame || unit->bytes.size() > UINT32_MAX)
        throw std::runtime_error("Unexpected NVENC output");
    if (last_.bytes.empty()) {
        startup::mark("first_encode", {}, unit->output_us);
        ai_.video_started();
    }
    last_ = std::move(*unit);
    if (bitstream_.is_open()) {
        // Diagnostic runs only. AUs and the exact signed map given to NVENC
        // follow encoded.csv order, including all-zero fallback pictures.
        bitstream_.write(reinterpret_cast<const char*>(last_.bytes.data()), last_.bytes.size());
        maps_.write(reinterpret_cast<const char*>(qp.data()), qp.size());
    }
    result = {last_.bytes.data(), static_cast<uint32_t>(last_.bytes.size()),
              last_.idr, static_cast<int>(last_.average_qp)};
    if (timeline_.is_open()) {
        timeline_ << std::format("{},{},{},{},{},{},{},{},{},{},{},{},{},{},{}",
            frame.frame, input.rtp, frame.source_us, last_.submit_us, last_.output_us, input.budget_bps,
            input.allocation_bps, bitrate_, result.size, occupied, input.request_key, input.force_idr,
            result.idr, int(changed), result.qp);
        if (hardware_) {
            timeline_ << ',' << stamp.draw << ',' << stamp.wgc << ',' << stamp.capture;
        }
        timeline_ << '\n';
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
            } catch (const winrt::hresult_error& error) {
                startup::failure("encoder_readback", error.code(), static_cast<RtcH264*>(ctx)->gpu_.device.Get());
                return 0;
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
            } catch (const winrt::hresult_error& error) {
                startup::failure("nvenc_encode", error.code(), static_cast<RtcH264*>(ctx)->gpu_.device.Get());
                return 0;
            } catch (...) { return 0; }
        },
        nullptr, fps_, int(hardware_), nullptr, nullptr, nullptr
    };
}

} // namespace flux
