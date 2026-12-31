#pragma once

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
    bool paused = false;
    std::wstring reason;

    bool operator==(const RtcStatus&) const = default;
};

// Owned and driven by the session's UI thread.
class RtcPanel {
public:
    RtcPanel(bool host, bool h264);
    ~RtcPanel();

    bool pump();
    unsigned take_key();
    void image(const std::uint8_t* bgra); // Copies the selected mode's tightly packed top-down BGRA frame.
    void update(const RtcStatus& status);
    void snapshot(const std::filesystem::path& file);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace flux
