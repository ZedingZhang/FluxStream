#pragma once

#include "capture/device.h"
#include "capture/timing.h"
#include "session/input.h"
#include "roi/policy.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace flux {

enum class RtcPhase { waiting, connecting, live, disconnected, failed };

struct RtcStatus {
    RtcPhase phase = RtcPhase::waiting;
    bool pair = false, channel = false, control = false;
    unsigned frames = 0, first_ms = 0;
    unsigned budget_bps = 0, applied_bps = 0, idrs = 0, encoded = 0, readbacks = 0;
    bool paused = false, replay = false;
    roi::Status ai = roi::Status::absent;
    unsigned epoch = 0, response = 0, keys = 0, latency_ms = 0;
    bool dragging = false;
    std::wstring reason;

    bool operator==(const RtcStatus&) const = default;
};

// Owned and driven by the session's UI thread.
class RtcPanel {
public:
    struct Presentation {
        Micros draw = 0, present = 0, returned = 0;
        unsigned frame = 0, response = 0;
        bool stale = false, minimized = false;
    };
    RtcPanel(bool host, bool h264, unsigned gpuFps);
    ~RtcPanel();

    void show();
    bool pump();
    const Device* native_device() const;
    Presentation present_native(ID3D11Texture2D* texture);
    unsigned take_key();
    ViewerInput& input();
    void image(const std::uint8_t* bgra); // Copies the selected mode's tightly packed top-down BGRA frame.
    void update(const RtcStatus& status);
    void snapshot(const std::filesystem::path& file);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace flux
