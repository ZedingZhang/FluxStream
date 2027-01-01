#pragma once

#include "capture/timing.h"

#include <d3d11.h>
#include <filesystem>
#include <string>
#include <string_view>

namespace flux::startup {

// One RTC session per process. Open before starting any worker. Only short
// internal identifiers and numeric fields belong in this diagnostic file.
void open(const std::filesystem::path& directory, bool host, Micros entry);
// Controlled faults are opt-in for a GPU lab child with a report directory.
bool test(std::string_view scenario) noexcept;
void arm_device_fault() noexcept;
bool device_fault_ready() noexcept;
void mark(std::string_view event, std::string_view detail = {}, Micros at = 0) noexcept;
std::string luid(ID3D11Device* gpu);
void device(std::string_view event, ID3D11Device* gpu) noexcept;
void failure(std::string_view stage, HRESULT hr, ID3D11Device* gpu = nullptr) noexcept;

} // namespace flux::startup
