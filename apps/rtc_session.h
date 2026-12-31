#pragma once

#include "video/rtc_decoder.h"

namespace flux {
// Only Viewer provides a decoder factory. Host owns the test source.
int run_rtc(int argc, wchar_t** argv, RtcDecoderFactory createDecoder);
}
