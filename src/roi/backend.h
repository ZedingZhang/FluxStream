#pragma once

#include "policy.h"

struct ID3D11Device;
struct ID3D11Texture2D;

namespace flux::roi {

constexpr bool valid_plan_size(std::uintmax_t bytes) { return bytes >= 1024 && bytes <= 64 * 1024 * 1024; }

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

// v2 reports initialization directly to the host's timeline. The callbacks
// are only used during open. Backend and the v1 probe ABI stay unchanged.
struct InitTrace {
    void (*mapped)(ID3D11Device*, int ordinal) noexcept;
    void (*failure)(const char* stage, long hr, ID3D11Device*) noexcept;
};
using OpenBackendV2 = bool (*)(ID3D11Device*, const wchar_t*, Backend*, const InitTrace*) noexcept;

} // namespace flux::roi
