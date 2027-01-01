#include "rtc_receiver.h"
#include "flux_rtc.h"
#include "session/startup.h"
#include "video/decoder.h"
#include "video/rtc_decoder.h"

#include <winrt/base.h>
#include <array>
#include <atomic>
#include <optional>

namespace flux {
namespace {

class SoftwareReceiver final : public RtcReceiver {
public:
    unsigned in_use() const override { return 0; }
    FrH264 callbacks() override
    {
        FrH264 result{};
        result.context = &decoder_;
        result.decode = [](void* ctx, const uint8_t* data, uint32_t size, uint32_t rtp, FrPlanes* out) -> int {
            try {
                static_cast<RtcDecoder*>(ctx)->decode({data, size}, rtp, out->y, out->stride_y,
                                                     out->u, out->stride_u, out->v, out->stride_v);
                return 1;
            } catch (...) { return 0; }
        };
        return result;
    }

private:
    RtcDecoder decoder_;
};

class HardwareReceiver final : public RtcReceiver {
public:
    HardwareReceiver(const Device& gpu, unsigned fps, HANDLE ready) : gpu_(gpu), fps_(fps), ready_(ready) {}

    unsigned dropped() const override { return dropped_.load(); }

    unsigned in_use() const override
    {
        unsigned count = 0;
        for (const auto& slot : busy_)
            count += slot.load();
        return count;
    }

    FrH264 callbacks() override
    {
        FrH264 result{};
        result.context = this;
        result.hardware = 1;
        result.fps = fps_;
        result.decode_native = [](void* ctx, const uint8_t* data, uint32_t size, uint32_t rtp,
                                  int idr, FrDecoded* out) -> int {
            return static_cast<HardwareReceiver*>(ctx)->decode({data, size}, rtp, idr != 0, *out);
        };
        result.release_native = [](void* ctx, uint32_t slot) {
            static_cast<HardwareReceiver*>(ctx)->busy_[slot] = false;
        };
        result.notify_frame = [](void* ctx) { SetEvent(static_cast<HardwareReceiver*>(ctx)->ready_); };
        return result;
    }

private:
    int decode(std::span<const uint8_t> data, uint32_t rtp, bool idr, FrDecoded& result) noexcept
    {
        std::optional<unsigned> slot;
        try {
            result.received_us = now_us();
            // The sink and UI may still own all four BGRA destinations.
            // Never block the decode queue or overwrite an outstanding lease.
            for (unsigned i = 0; i < busy_.size(); ++i) {
                if (!busy_[i].exchange(true)) {
                    slot = i;
                    break;
                }
            }
            if (!decoder_)
                decoder_.emplace(gpu_, FR_WIDTH, FR_HEIGHT, fps_);
            const auto pts = static_cast<int64_t>(rtp) * 1'000'000 / 90'000;
            result.texture = decoder_->decode(data, pts, idr, slot);
            if (!slot) {
                if (const auto hr = gpu_.device->GetDeviceRemovedReason(); FAILED(hr)) {
                    startup::failure("decoder_device_removed", hr, gpu_.device.Get());
                    return 0;
                }
                if (++dropped_ == 1)
                    startup::mark("decoder_pool_full");
                return FR_DECODE_NO_OUTPUT;
            }
            result.converted_us = now_us();
            result.decoded_us = decoder_->decoded_us();
            result.slot = *slot;
            result.slice = decoder_->slice();
            result.array_size = decoder_->array_size();
            return 1;
        } catch (const winrt::hresult_error& error) {
            startup::failure(decoder_ ? "d3d11va_convert" : "d3d11va_initialization",
                             error.code(), gpu_.device.Get());
        } catch (...) {
            // FFmpeg errors can hide a removed device behind AVERROR.
            const auto hr = gpu_.device->GetDeviceRemovedReason();
            if (FAILED(hr))
                startup::failure("decoder_device_removed", hr, gpu_.device.Get());
            else
                startup::failure("d3d11va_decode", E_FAIL, gpu_.device.Get());
        }
        if (slot)
            busy_[*slot] = false;
        return 0;
    }

    Device gpu_;
    unsigned fps_;
    HANDLE ready_;
    std::atomic_uint dropped_ = 0;
    std::array<std::atomic_bool, HardwareDecoder::output_slots> busy_{};
    std::optional<HardwareDecoder> decoder_;
};
} // namespace

std::unique_ptr<RtcReceiver> make_rtc_receiver(const Device* gpu, unsigned fps, HANDLE ready)
{
    if (gpu)
        return std::make_unique<HardwareReceiver>(*gpu, fps, ready);
    return std::make_unique<SoftwareReceiver>();
}

} // namespace flux
