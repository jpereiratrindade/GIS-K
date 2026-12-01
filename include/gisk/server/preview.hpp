#pragma once

#include "gisk/core/error.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <span>

namespace gisk::server {

/// Renders a bounded-size PNG preview (base64-encoded) of a raster or thematic mask
/// using GDAL /vsimem/ without modifying the original file.
[[nodiscard]] Result<nlohmann::json> render_raster_preview(
    const std::filesystem::path& raster_path,
    int max_dim = 1200,
    std::span<const std::filesystem::path> allowed_roots = {});

} // namespace gisk::server
