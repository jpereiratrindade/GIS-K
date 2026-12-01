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
#include <vector>

namespace gisk::ops {

enum class ClassifyMethod {
    ArborealExG,
    SpectralIndex,
    UnsupervisedKMeans,
    SupervisedKnn,
};

[[nodiscard]] constexpr std::string_view to_string(ClassifyMethod m) noexcept {
    switch (m) {
        case ClassifyMethod::ArborealExG:        return "arboreal_exg";
        case ClassifyMethod::SpectralIndex:      return "spectral_index";
        case ClassifyMethod::UnsupervisedKMeans: return "unsupervised_kmeans";
        case ClassifyMethod::SupervisedKnn:      return "supervised_knn";
    }
    return "arboreal_exg";
}

struct TrainingSample {
    std::uint8_t class_id = 1;
    int col = -1;   // pixel column if >= 0
    int row = -1;   // pixel row if >= 0
    double x = 0.0; // map X if col < 0
    double y = 0.0; // map Y if row < 0
};

struct ClassifyOptions {
    ClassifyMethod method = ClassifyMethod::ArborealExG;

    // ArborealExG / SpectralIndex parameters
    std::string spectral_index = "exg"; // "exg" | "ngrdi" | "vari" | "ndvi" | "ndwi"
    double index_threshold = 0.08;
    double exg_threshold = 0.08;
    double ngrdi_threshold = 0.0;
    double min_luma = 15.0; // exclude deep shadow / black border
    int morph_radius = 1;   // 0..5 px opening+closing cleanup
    int nir_band = 0;       // 1-based NIR band index (0 = none)

    // UnsupervisedKMeans parameters
    int clusters = 3;       // 2..16
    int kmeans_iterations = 20;
    std::uint64_t seed = 42;

    // SupervisedKnn parameters
    int knn_k = 5;
    bool use_glcm = false;
    std::vector<TrainingSample> training_samples;
    std::optional<std::filesystem::path> model_in_path = std::nullopt;
    std::optional<std::filesystem::path> model_out_path = std::nullopt;

    std::optional<std::filesystem::path> allowed_root = std::nullopt;
    std::uint64_t max_pixels = 1'000'000'000ULL;
    std::stop_token stop_token{};
};

struct ClassifyResult {
    std::string output_mask_path;
    std::string method;
    int width = 0;
    int height = 0;
    std::uint64_t valid_pixels = 0;
    std::uint64_t nodata_pixels = 0;
    std::uint64_t positive_pixels = 0; // class 1 count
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

/// Parses ClassifyOptions from a JSON object (shared by REST and MCP).
[[nodiscard]] ClassifyOptions classify_options_from_json(const nlohmann::json& j);

} // namespace gisk::ops
