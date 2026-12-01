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

enum class ClassifyMethod {
    ArborealExG,
    UnsupervisedKMeans,
};

[[nodiscard]] constexpr std::string_view to_string(ClassifyMethod m) noexcept {
    switch (m) {
        case ClassifyMethod::ArborealExG:        return "arboreal_exg";
        case ClassifyMethod::UnsupervisedKMeans: return "unsupervised_kmeans";
    }
    return "arboreal_exg";
}

struct ClassifyOptions {
    ClassifyMethod method = ClassifyMethod::ArborealExG;
    double exg_threshold = 0.08;
    double ngrdi_threshold = 0.0;
    double min_luma = 15.0; // exclude deep shadow / black border
    int morph_radius = 1;   // 0..5 px opening+closing cleanup
    int clusters = 3;       // for UnsupervisedKMeans (2..16)
    int kmeans_iterations = 20;
    std::uint64_t seed = 42;
    std::optional<std::filesystem::path> allowed_root = std::nullopt;
    std::uint64_t max_pixels = 100'000'000ULL;
    std::stop_token stop_token{};
};

struct ClassifyResult {
    std::string output_mask_path;
    std::string method;
    int width = 0;
    int height = 0;
    std::uint64_t valid_pixels = 0;
    std::uint64_t nodata_pixels = 0;
    std::uint64_t positive_pixels = 0; // class 1 count for ArborealExG
    double positive_fraction = 0.0;
    core::SpatialReferenceInfo srs;
    core::ExecutionManifest manifest;

    [[nodiscard]] nlohmann::json to_json() const;
};

/// Generates a georeferenced thematic mask GeoTIFF from an RGB/multiband orthophoto.
/// Preserves exact GeoTransform and SRS, excludes NoData/alpha=0 pixels, and records provenance.
[[nodiscard]] Result<ClassifyResult> classify_raster(
    const std::filesystem::path& input_raster,
    const std::filesystem::path& output_mask,
    const ClassifyOptions& options = {});

} // namespace gisk::ops
