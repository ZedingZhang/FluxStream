#pragma once

#include <cstdint>
#include <span>

namespace flux {

struct NalTypes {
    bool sps = false, pps = false, idr = false, nonIdr = false;
    bool complete(bool keyframe) const
    {
        return keyframe ? idr && !nonIdr && sps && pps : !idr && nonIdr;
    }
};

// Start codes are not part of the escaped payload. Handle both 3 and 4 bytes.
inline NalTypes nal_types(std::span<const std::uint8_t> au)
{
    NalTypes types;
    unsigned zeroes = 0;
    for (std::size_t i = 0; i < au.size(); ++i) {
        if (au[i] == 0) {
            ++zeroes;
            continue;
        }
        if (zeroes >= 2 && au[i] == 1 && i + 1 < au.size()) {
            switch (au[++i] & 31) {
            case 1: types.nonIdr = true; break;
            case 5: types.idr = true; break;
            case 7: types.sps = true; break;
            case 8: types.pps = true; break;
            }
        }
        zeroes = 0;
    }
    return types;
}

} // namespace flux
