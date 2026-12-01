#pragma once

#include "gisk/core/error.hpp"

#include <nlohmann/json.hpp>
#include <ogr_geometry.h>
#include <ogr_spatialref.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace gisk::ops {

struct GeometryValidationIssue {
    std::int64_t fid = -1;
    std::string reason;
};

struct GeometryValidationReport {
    std::string path;
    std::string layer_name;
    std::int64_t total_features = 0;
    std::int64_t valid_features = 0;
    std::int64_t invalid_features = 0;
    std::int64_t null_geometries = 0;
    std::vector<GeometryValidationIssue> issues;

    [[nodiscard]] bool all_valid() const noexcept {
        return invalid_features == 0 && null_geometries == 0;
    }

    [[nodiscard]] nlohmann::json to_json() const;
};

struct MeasurementResult {
    double value = 0.0;
    std::string unit;   // "m2" or "m"
    std::string method; // "planar_projected" or "geodesic_ellipsoidal"
};

struct LayerMeasurementSummary {
    std::string path;
    std::string layer_name;
    std::int64_t feature_count = 0;
    double total_area_m2 = 0.0;
    double total_perimeter_m = 0.0;
    std::string method;

    [[nodiscard]] nlohmann::json to_json() const;
};

/// Calculates area in square meters compatible with the declared SRS.
/// Rejects missing SRS (GIS-K-CONST-001 §8).
[[nodiscard]] Result<MeasurementResult> calculate_area(
    const OGRGeometry& geometry,
    const OGRSpatialReference* srs);

/// Calculates perimeter/length in meters compatible with the declared SRS.
/// Rejects missing SRS (GIS-K-CONST-001 §8).
[[nodiscard]] Result<MeasurementResult> calculate_perimeter(
    const OGRGeometry& geometry,
    const OGRSpatialReference* srs);

/// Validates all geometries in a vector layer using GEOS-backed OGRGeometry::IsValid().
[[nodiscard]] Result<GeometryValidationReport> validate_geometry(
    const std::filesystem::path& vector_path,
    const std::string& layer_name = "",
    const std::optional<std::filesystem::path>& allowed_root = std::nullopt);

/// Measures total area (m2) and total perimeter (m) across all features in a vector layer.
[[nodiscard]] Result<LayerMeasurementSummary> measure_vector_layer(
    const std::filesystem::path& vector_path,
    const std::string& layer_name = "",
    const std::optional<std::filesystem::path>& allowed_root = std::nullopt);

} // namespace gisk::ops
