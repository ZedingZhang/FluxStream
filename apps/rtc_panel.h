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
    std::wstring reason;

    bool operator==(const RtcStatus&) const = default;
};

// Owned and driven by the session's UI thread.
class RtcPanel {
public:
    explicit RtcPanel(bool host);
    ~RtcPanel();

    bool pump();
    void image(const std::uint8_t* bgra); // Copies one tightly packed 1280 x 720 top-down frame.
    void update(const RtcStatus& status);
    void snapshot(const std::filesystem::path& file);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace flux
