#pragma once

#include "gisk/core/error.hpp"
#include "gisk/core/provenance.hpp"
#include "gisk/core/spatial_ref.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <flat_map>
#include <optional>
#include <string>

namespace gisk::ops {

struct PolygonizeOptions {
    int band_index = 1;
    bool connectedness_8 = false;
    bool use_mask_band = true;
    std::optional<double> explicit_nodata = std::nullopt;
    bool exclude_zero = false;
    std::string class_field_name = "class_id";
    std::string layer_name = "polygons";
    std::string output_driver = "GPKG";
    bool validate_and_fix = true;
    bool compute_metrics = true;
    double min_area_m2 = 0.0;
    std::flat_map<std::int64_t, std::string> class_labels;
    std::optional<std::filesystem::path> reference_orthophoto = std::nullopt;
    std::optional<std::filesystem::path> allowed_root = std::nullopt;
    std::uint64_t max_pixels = 1'000'000'000ULL;
};

struct PolygonizeResult {
    std::string output_path;
    std::int64_t polygon_count = 0;
    std::int64_t valid_geometry_count = 0;
    std::int64_t repaired_geometry_count = 0;
    double total_area_m2 = 0.0;
    double total_perimeter_m = 0.0;
    std::string measurement_method;
    core::SpatialReferenceInfo srs;
    core::ExecutionManifest manifest;

    [[nodiscard]] nlohmann::json to_json() const;
};

struct ExportVectorOptions {
    std::string output_driver = "GPKG";
    std::string layer_name = "";
    std::optional<std::filesystem::path> allowed_root = std::nullopt;
};

/// Polygonizes a thematic raster band into a georeferenced vector layer,
/// enforcing CRS presence, NoData exclusion, geometry validation, and metric calculation.
[[nodiscard]] Result<PolygonizeResult> polygonize(
    const std::filesystem::path& input_raster,
    const std::filesystem::path& output_vector,
    const PolygonizeOptions& options = {});

/// Exports a vector dataset to another OGR-supported format while preserving SRS and provenance.
[[nodiscard]] Result<core::ExecutionManifest> export_vector(
    const std::filesystem::path& input_vector,
    const std::filesystem::path& output_vector,
    const ExportVectorOptions& options = {});

} // namespace gisk::ops
