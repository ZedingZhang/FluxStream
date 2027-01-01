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
void mark(std::string_view event, std::string_view detail = {}, Micros at = 0) noexcept;
std::string luid(ID3D11Device* gpu);
void device(std::string_view event, ID3D11Device* gpu) noexcept;
void failure(std::string_view stage, HRESULT hr, ID3D11Device* gpu = nullptr) noexcept;

} // namespace flux::startup
