#include "gisk/ops/features.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace gisk::ops {

GlcmFeatures compute_glcm_window(
    std::span<const std::uint8_t> gray,
    std::span<const std::uint8_t> valid_mask,
    int width,
    int height,
    int cx,
    int cy,
    int radius) noexcept {
    constexpr int kLevels = 16;
    std::array<std::uint16_t, kLevels * kLevels> glcm{};
    std::uint32_t total_pairs = 0;

    const int y0 = std::max(0, cy - radius);
    const int y1 = std::min(height - 1, cy + radius);
    const int x0 = std::max(0, cx - radius);
    const int x1 = std::min(width - 1, cx + radius);

    auto quantize = [](std::uint8_t v) noexcept -> int {
        return std::min(kLevels - 1, static_cast<int>(v >> 4));
    };

    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                                    static_cast<std::size_t>(x);
            if (valid_mask[idx] == 0) {
                continue;
            }
            const int q1 = quantize(gray[idx]);

            // Horizontal neighbor (0 deg)
            if (x + 1 <= x1) {
                const std::size_t idx_r = idx + 1;
                if (valid_mask[idx_r] != 0) {
                    const int q2 = quantize(gray[idx_r]);
                    glcm[static_cast<std::size_t>(q1 * kLevels + q2)]++;
                    glcm[static_cast<std::size_t>(q2 * kLevels + q1)]++;
                    total_pairs += 2;
                }
            }
            // Vertical neighbor (90 deg)
            if (y + 1 <= y1) {
                const std::size_t idx_d = idx + static_cast<std::size_t>(width);
                if (valid_mask[idx_d] != 0) {
                    const int q2 = quantize(gray[idx_d]);
                    glcm[static_cast<std::size_t>(q1 * kLevels + q2)]++;
                    glcm[static_cast<std::size_t>(q2 * kLevels + q1)]++;
                    total_pairs += 2;
                }
            }
        }
    }

    GlcmFeatures out;
    if (total_pairs == 0) {
        return out;
    }

    const float inv = 1.0f / static_cast<float>(total_pairs);
    for (int i = 0; i < kLevels; ++i) {
        for (int j = 0; j < kLevels; ++j) {
            const std::uint16_t count = glcm[static_cast<std::size_t>(i * kLevels + j)];
            if (count == 0) {
                continue;
            }
            const float p = static_cast<float>(count) * inv;
            const float diff = static_cast<float>(i - j);
            out.contrast += p * diff * diff;
            out.homogeneity += p / (1.0f + std::abs(diff));
            out.energy += p * p;
            out.entropy -= p * std::log2(p);
        }
    }
    return out;
}

double compute_spectral_index(
    std::string_view index_name,
    double r,
    double g,
    double b,
    double nir) noexcept {
    constexpr double eps = 1e-6;
    if (index_name == "exg") {
        const double sum = r + g + b;
        if (sum < 1.0) return 0.0;
        return (2.0 * g - r - b) / sum;
    }
    if (index_name == "ngrdi") {
        return (g - r) / (g + r + eps);
    }
    if (index_name == "vari") {
        return (g - r) / (g + r - b + eps);
    }
    if (index_name == "ndvi") {
        return (nir - r) / (nir + r + eps);
    }
    if (index_name == "ndwi") {
        return (g - nir) / (g + nir + eps);
    }
    return 0.0;
}

} // namespace gisk::ops
