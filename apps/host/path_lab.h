#pragma once

#include <filesystem>
#include <string_view>

namespace flux {

struct Device;
void path_lab(const Device& gpu, const std::filesystem::path& directory, std::wstring_view mode, unsigned seed);

} // namespace flux
