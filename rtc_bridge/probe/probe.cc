#include <cstddef>
#include <cstdint>
#include <cstdio>

#include "modules/rtp_rtcp/source/byte_io.h"
#include "rtc_base/numerics/exp_filter.h"

static_assert(sizeof(void*) == 8, "Start in an x64 Native Tools shell.");

int main() {
    // Check a 90 kHz video timestamp increment at 60 fps in network byte order.
    std::uint8_t bytes[4]{};
    webrtc::ByteWriter<std::uint32_t>::WriteBigEndian(bytes, 90000 / 60);
    if (bytes[0] != 0 || bytes[1] != 0 || bytes[2] != 0x05 || bytes[3] != 0xdc ||
        webrtc::ByteReader<std::uint32_t>::ReadBigEndian(bytes) != 1500) {
        std::fputs("WebRTC byte order check failed\n", stderr);
        return 1;
    }

    // Link an unmodified .cc file and exercise its state, including Reset.
    webrtc::ExpFilter filter(0.5f);
    if (filter.Apply(1, 8) != 8 || filter.Apply(1, 2) != 5 || filter.Apply(2, 1) != 2) {
        std::fputs("WebRTC exponential filter check failed\n", stderr);
        return 2;
    }
    filter.Reset(0.25f);
    if (filter.Apply(1, 4) != 4) {
        return 3;
    }
    std::puts("PASS: WebRTC byte_io and ExpFilter (isolated sources only)");
    return 0;
}
