#pragma once

#include "capture/device.h"
#include "capture/timing.h"

#include <functional>
#include <stop_token>

namespace flux {

// WGC owns the BGRA texture. Consume it before returning from the callback.
using RtcCaptureCallback = std::function<void(ID3D11Texture2D* bgra, std::uint32_t content,
                                              Micros source_us, Micros wgc_us, Micros capture_us)>;
void run_rtc_capture(const Device& gpu, unsigned fps, std::stop_token stop,
                     const RtcCaptureCallback& onFrame);

class LocalVideo;
void run_local_capture(const Device& gpu, LocalVideo& local);

} // namespace flux
