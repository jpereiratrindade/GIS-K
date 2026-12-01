#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace gisk::ops {

/// Second-order GLCM texture descriptors computed in a local window.
struct GlcmFeatures {
    float contrast = 0.0f;
    float homogeneity = 0.0f;
    float energy = 0.0f;
    float entropy = 0.0f;
};

/// Computes 16-level quantized symmetric GLCM features (0 deg and 90 deg)
/// over a square window of radius `radius` centered at (cx, cy).
[[nodiscard]] GlcmFeatures compute_glcm_window(
    std::span<const std::uint8_t> gray,
    std::span<const std::uint8_t> valid_mask,
    int width,
    int height,
    int cx,
    int cy,
    int radius = 2) noexcept;

/// Computes normalized spectral index value for a single pixel.
/// Supported indices: "exg", "ngrdi", "vari", "ndvi", "ndwi".
[[nodiscard]] double compute_spectral_index(
    std::string_view index_name,
    double r,
    double g,
    double b,
    double nir = 0.0) noexcept;

} // namespace gisk::ops
