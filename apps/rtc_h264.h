#pragma once

#include "flux_rtc.h"
#include "video/nvenc.h"
#include "roi/stream.h"

#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>

namespace flux {

// One per peer, owned until all WebRTC codec queues and the producer stop.
// The producer writes a slot only after the last native frame releases it.
class RtcH264 {
public:
    struct AiOptions {
        std::filesystem::path plan;
        roi::Mode mode;
        bool record;
        unsigned vbvFrames;
    };
    RtcH264(const std::filesystem::path& directory, unsigned fps, bool hardware, const AiOptions& options);
    struct CaptureTime { Micros draw = 0, wgc = 0, capture = 0; roi::View view; };
    roi::Stream& ai() { return ai_; }
    FrH264 callbacks();
    const Device& device() const { return gpu_; }
    bool submit(const FrApi& api, FrPeer* peer, ID3D11Texture2D* nv12, unsigned frame, CaptureTime stamp);
    unsigned dropped() const { return dropped_; }
    unsigned in_use() const;
    void drain() { if (encoder_) encoder_->finish(); }
    ReadTotals readbacks() const
    {
        std::lock_guard lock(readLock_);
        return *gpu_.reads;
    }
    unsigned changes() const { return changes_; }

private:
    struct Slot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        std::atomic_bool busy = false;
        CaptureTime stamp;
    };
    void encode(const FrTexture& frame, const FrEncode& input, FrUnit& result);
    void read(const FrTexture& frame, FrPlanes& output);
    Device gpu_;
    roi::Stream ai_;
    std::array<Slot, 4> slots_;
    std::atomic_uint dropped_{}, changes_{};
    mutable std::mutex readLock_;
    unsigned bitrate_ = FR_MAX_BPS;
    std::optional<NvEncoder> encoder_;
    unsigned fps_;
    bool hardware_;
    AccessUnit last_;
    std::ofstream bitstream_, maps_;
    std::ofstream timeline_;
};
} // namespace flux
