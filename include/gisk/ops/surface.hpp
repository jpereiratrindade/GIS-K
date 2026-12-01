#pragma once

#include "gisk/core/error.hpp"
#include "gisk/core/provenance.hpp"
#include "gisk/core/spatial_ref.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>

namespace gisk::ops {

struct RasterDiffOptions {
    int band_a = 1;
    int band_b = 1;
    std::optional<double> clamp_min = std::nullopt; // e.g. 0.0 for CHM (DSM - DTM)
    float output_nodata = -9999.0f;
    std::optional<std::filesystem::path> allowed_root = std::nullopt;
    std::uint64_t max_pixels = 1'000'000'000ULL;
    std::stop_token stop_token{};
};

struct RasterDiffResult {
    std::string output_path;
    int width = 0;
    int height = 0;
    std::uint64_t valid_pixels = 0;
    double min_value = 0.0;
    double max_value = 0.0;
    double mean_value = 0.0;
    core::SpatialReferenceInfo srs;
    core::ExecutionManifest manifest;

    [[nodiscard]] nlohmann::json to_json() const;
};

struct ZonalStatsOptions {
    int band_index = 1;
    std::string layer_name = "";
    std::string field_prefix = "val";
    bool compute_shape_index = true;
    std::optional<std::filesystem::path> allowed_root = std::nullopt;
    std::stop_token stop_token{};
};

struct ZonalStatsResult {
    std::string output_path;
    std::int64_t feature_count = 0;
    std::int64_t enriched_count = 0;
    core::ExecutionManifest manifest;

    [[nodiscard]] nlohmann::json to_json() const;
};

/// Computes pixel-wise difference (raster_a - raster_b), e.g. CHM = DSM - DTM.
/// Automatically aligns/resamples raster_b to raster_a's grid if dimensions differ (requires compatible CRS).
[[nodiscard]] Result<RasterDiffResult> raster_diff(
    const std::filesystem::path& raster_a,
    const std::filesystem::path& raster_b,
    const std::filesystem::path& output_raster,
    const RasterDiffOptions& options = {});

/// Enriches each polygon in `input_vector` with zonal statistics from `value_raster`
/// (mean, stddev, min, max, pixel count) and optional shape_index, writing to `output_vector`.
[[nodiscard]] Result<ZonalStatsResult> zonal_stats(
    const std::filesystem::path& input_vector,
    const std::filesystem::path& value_raster,
    const std::filesystem::path& output_vector,
    const ZonalStatsOptions& options = {});

} // namespace gisk::ops
