#pragma once

#include "capture/timing.h"
#include "protocol.h"

namespace flux {

// An IDR replay carries new media time, but keeps the original content timestamps.
inline void validate_timeline(const Message& video, Micros arrival)
{
    if (video.kind != Kind::video || video.source_us <= 0 ||
        video.source_us > video.capture_us || video.capture_us > video.media_us ||
        video.media_us > arrival || (video.replay && !video.idr))
        throw ProtocolError("Invalid frame timeline or replay");
}

} // namespace flux
