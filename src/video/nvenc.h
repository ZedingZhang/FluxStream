#pragma once

#include "capture/device.h"
#include "capture/timing.h"

#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace flux {

struct EncoderConfig {
    unsigned width = 1920, height = 1080, bitrate = 2'000'000, fps = 30;
    bool qpMap = false, async = true, bgra = false;
    unsigned level = 0; // H.264 level_idc, zero selects automatically.
    bool spatialAq = false;
    unsigned vbvFrames = 2; // Only the diagnostic step experiment requests one frame.
};

struct AccessUnit {
    std::vector<std::uint8_t> bytes;
    std::uint64_t frame;
    bool idr;
    unsigned slot, average_qp;
    // Same QPC clock as capture. Readiness is observed, not a GPU timestamp.
    Micros copy_us, submit_us, ready_us, output_us;
};

// Only this initialization error permits one plain-encoder attempt.
struct QpMapRejected final : std::runtime_error {
    QpMapRejected() : std::runtime_error("NVENC rejected parameters with QP maps enabled") {}
};

// Use from the thread that owns the D3D11 immediate context.
class NvEncoder {
public:
    NvEncoder(const Device& gpu, EncoderConfig config);
    ~NvEncoder();
    // Hardware capabilities and initial settings, including the starting bitrate.
    std::string capabilities_json() const;
    bool can_submit() const;
    // Receive all submitted pictures first. Pause by withholding input.
    void reconfigure(unsigned bitrate);
    void submit(ID3D11Texture2D* input, std::uint64_t frame, bool forceIdr,
                std::span<const std::int8_t> qp = {});
    // On shutdown call finish() once, then receive(true) until empty.
    void finish();
    std::optional<AccessUnit> receive(bool wait);

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace flux
