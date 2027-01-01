#pragma once

#include "host/rtc_capture.h"
#include "viewer/rtc_receiver.h"

namespace flux {
// Only Viewer provides a decoder factory. Host owns the test source.
using RtcCapture = decltype(&run_rtc_capture);
int run_rtc(int argc, wchar_t** argv, RtcReceiverFactory createReceiver, RtcCapture capture = nullptr,
            unsigned replayBudget = 0);
}
