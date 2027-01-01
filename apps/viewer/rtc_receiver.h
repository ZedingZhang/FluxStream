#pragma once

#include "capture/device.h"

struct FrH264;

namespace flux {

// Lifetime extends past FrPeer::destroy, including all outstanding surfaces.
class RtcReceiver {
public:
    virtual ~RtcReceiver() = default;
    virtual FrH264 callbacks() = 0;
    virtual unsigned in_use() const = 0;
    virtual unsigned dropped() const { return 0; }
};

std::unique_ptr<RtcReceiver> make_rtc_receiver(const Device* gpu, unsigned fps, HANDLE ready);
using RtcReceiverFactory = decltype(&make_rtc_receiver);

} // namespace flux
