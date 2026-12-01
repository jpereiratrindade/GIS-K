#pragma once

#include <string_view>

namespace gisk {

inline constexpr std::string_view kVersion = GISK_VERSION_STRING;
inline constexpr std::string_view kConstitutionId = "GIS-K-CONST-001";

[[nodiscard]] std::string_view gdal_version() noexcept;

} // namespace gisk
