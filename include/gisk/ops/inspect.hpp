#pragma once

#include "gisk/core/error.hpp"
#include "gisk/core/spatial_ref.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <flat_map>
#include <optional>
#include <string>
#include <vector>

namespace gisk::ops {

struct BoundingBox {
    double min_x = 0.0;
    double min_y = 0.0;
    double max_x = 0.0;
    double max_y = 0.0;
};

struct BandMetadata {
    int index = 1;
    std::string data_type;
    std::optional<double> nodata_value;
    std::string color_interpretation;
    int block_width = 0;
    int block_height = 0;
    std::optional<double> min;
    std::optional<double> max;
    std::optional<double> mean;
    std::optional<double> stddev;
};

struct RasterMetadata {
    std::string path;
    std::string sha256;
    std::uint64_t size_bytes = 0;
    std::string driver_short_name;
    std::string driver_long_name;
    int width = 0;
    int height = 0;
    int band_count = 0;
    bool has_geotransform = false;
    std::array<double, 6> geotransform{};
    BoundingBox extent{};
    double pixel_width = 0.0;
    double pixel_height = 0.0;
    core::SpatialReferenceInfo srs;
    std::vector<BandMetadata> bands;
    std::flat_map<std::string, std::string> metadata;

    [[nodiscard]] nlohmann::json to_json() const;
};

struct InspectOptions {
    bool compute_statistics = false;
    std::optional<std::filesystem::path> allowed_root = std::nullopt;
};

struct FieldSchema {
    std::string name;
    std::string type_name;
    int width = 0;
    int precision = 0;
    bool nullable = true;
};

struct VectorLayerMetadata {
    std::string name;
    std::string geometry_type;
    std::int64_t feature_count = 0;
    core::SpatialReferenceInfo srs;
    bool has_extent = false;
    BoundingBox extent{};
    std::vector<FieldSchema> fields;
};

struct VectorMetadata {
    std::string path;
    std::string sha256;
    std::uint64_t size_bytes = 0;
    std::string driver_short_name;
    std::string driver_long_name;
    std::vector<VectorLayerMetadata> layers;

    [[nodiscard]] nlohmann::json to_json() const;
};

/// Inspects a raster dataset read-only and returns explicit metadata + SHA-256 identity.
[[nodiscard]] Result<RasterMetadata> inspect_raster(
    const std::filesystem::path& path,
    const InspectOptions& options = {});

/// Inspects a vector dataset read-only and returns explicit metadata + SHA-256 identity.
[[nodiscard]] Result<VectorMetadata> inspect_vector(
    const std::filesystem::path& path,
    const InspectOptions& options = {});

} // namespace gisk::ops
