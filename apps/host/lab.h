#pragma once

#include "video/readback.h"
#include "capture/timing.h"
#include <array>
#include <fstream>
#include <string>

namespace flux {

struct Lab {
    Lab(Readback& readback, const std::filesystem::path& path, unsigned seconds,
        std::uint32_t seed, unsigned resizeCount);
    void exercise(HWND source, HWND preview, Micros elapsed);
    void mark_drawn(std::uint32_t frame);
    bool accept(ID3D11Texture2D* image, const std::optional<Marker>& result,
                std::uint8_t epoch, std::uint32_t lastDrawn);
    void snapshot(IDXGISurface* preview);
    void record(UINT width, UINT height, std::uint8_t epoch, Micros wgc, Micros received, Micros submitted);
    bool finish(Micros elapsed);

    const Micros duration;
    const std::uint32_t seed;
    unsigned transitionBlanks = 0;
private:
    const unsigned targetResizes;
    struct SourceStamp {
        std::uint32_t frame;
        Micros submitted;
    };
    std::array<SourceStamp, 128> stamps{};
    const std::filesystem::path directory;
    Readback& readback;
    std::ofstream frames;
    Marker current{};
    unsigned count = 0, resizes = 0, restores = 0, stale = 0, crcErrors = 0;
    unsigned overlapFrames = 0, mismatches = 0;
    bool minimized = false, overlapping = false;
    Micros restoredAfter = 0;
    std::uint8_t capturedLayout = 0;
    UINT dpi = 0;
};

} // namespace flux
