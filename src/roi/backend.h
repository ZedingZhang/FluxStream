#pragma once

#include "policy.h"

struct ID3D11Device;
struct ID3D11Texture2D;

namespace flux::roi {

// Versioned optional DLL. A stream owns exactly one worker and one in-flight
// ticket. poll returns 1 after D2H, 0 if still running, -1 on runtime failure.
struct Timing {
    Micros map_us, unmap_us, gpu_us, total_us;
    unsigned slot;
};
struct Backend {
    void* context = nullptr;
    bool (*start)(void*, ID3D11Texture2D*, unsigned delay_ms) noexcept = nullptr;
    int (*poll)(void*, std::int8_t*, Timing*) noexcept = nullptr;
    void (*close)(void*) noexcept = nullptr;
};
using OpenBackend = bool (*)(ID3D11Device*, const wchar_t*, Backend*) noexcept;

} // namespace flux::roi
