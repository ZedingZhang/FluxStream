#pragma once

#include "capture/device.h"
#include "capture/timing.h"

#include <memory>
#include <span>

namespace flux {

// AVFrame.data[1] stores an array index in a pointer-sized field. Validate
// the full value before converting it to the UINT used for a D3D11 view.
unsigned decoder_slice(const D3D11_TEXTURE2D_DESC& desc, std::uintptr_t index,
                       unsigned width, unsigned height);

// One H.264 access unit per call, in low-delay presentation order. Decode
// and consume the returned BGRA texture on the immediate-context thread.
class HardwareDecoder {
public:
    HardwareDecoder(const Device& gpu, unsigned width, unsigned height);
    ~HardwareDecoder();

    // Owned by the decoder and reused on the next decode.
    ID3D11Texture2D* decode(std::span<const std::uint8_t> annexB, std::int64_t pts, bool idr);
    unsigned slice() const;
    unsigned array_size() const;
    Micros decoded_us() const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace flux
