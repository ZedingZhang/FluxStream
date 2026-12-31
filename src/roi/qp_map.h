#pragma once

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace flux {

struct PixelRect {
    int left, top, right, bottom; // Half-open pixel bounds.
};

class QpMap {
public:
    QpMap(int width, int height) : width_(width), height_(height)
    {
        if (width <= 0 || height <= 0 || width > 16384 || height > 16384)
            throw std::invalid_argument("Invalid QP map dimensions");
        deltas_.resize(columns() * rows());
    }

    int columns() const { return (width_ + 15) / 16; }
    int rows() const { return (height_ + 15) / 16; }
    const std::vector<std::int8_t>& bytes() const { return deltas_; }
    void clear() { std::fill(deltas_.begin(), deltas_.end(), std::int8_t{}); }

    // A macroblock is selected if any visible pixel intersects the rectangle.
    void set(PixelRect area, int delta)
    {
        if (delta < -51 || delta > 51)
            throw std::invalid_argument("H.264 QP delta outside [-51, 51]");
        const int x0 = std::max(0, area.left), y0 = std::max(0, area.top);
        const int x1 = std::min(width_, area.right), y1 = std::min(height_, area.bottom);
        if (x0 >= x1 || y0 >= y1)
            return;
        for (int y = y0 / 16; y <= (y1 - 1) / 16; ++y) {
            auto row = deltas_.begin() + y * columns();
            std::fill(row + x0 / 16, row + (x1 + 15) / 16, static_cast<std::int8_t>(delta));
        }
    }

private:
    int width_, height_;
    std::vector<std::int8_t> deltas_;
};

} // namespace flux
