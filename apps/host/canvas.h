#pragma once

#include <cstdint>
#include <memory>
#include <string>

struct IDXGISurface;

namespace flux {

struct CanvasInput;

class Canvas {
public:
    Canvas();
    ~Canvas();

    void render(IDXGISurface* surface, std::uint32_t frameId, std::uint8_t epoch,
                std::uint32_t seed, bool drawMarker = true, const CanvasInput* input = nullptr);
    void reset();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// UTF-16 source strings for the frame, including rows clipped at the scroll edges.
std::wstring canvas_source_text(std::uint32_t frameId, std::uint8_t epoch, std::uint32_t seed);

} // namespace flux
