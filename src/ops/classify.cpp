#include "gisk/ops/classify.hpp"
#include "gisk/core/integrity.hpp"
#include "gisk/core/provenance.hpp"
#include "gisk/core/raii.hpp"
#include "gisk/ops/features.hpp"
#include "gisk/version.hpp"

#include <cpl_string.h>
#include <gdal_priv.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <flat_map>
#include <format>
#include <fstream>
#include <limits>
#include <random>
#include <vector>

namespace gisk::ops {

namespace {

/// Binary morphological operation (dilation or erosion) with circular structuring element.
void binary_morph_pass(const std::vector<std::uint8_t>& src,
                       std::vector<std::uint8_t>& dst,
                       int w,
                       int h,
                       int radius,
                       bool dilate) {
    dst.assign(src.size(), 0);
    const int r2 = radius * radius;

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(x);
            if (src[idx] == 255) {
                dst[idx] = 255;
                continue;
            }

            std::uint8_t out_val = dilate ? 0 : 1;
            bool done = false;
            for (int dy = -radius; dy <= radius && !done; ++dy) {
                const int ny = y + dy;
                if (ny < 0 || ny >= h) {
                    if (!dilate) {
                        out_val = 0;
                        done = true;
                    }
                    continue;
                }
                for (int dx = -radius; dx <= radius; ++dx) {
                    if (dx * dx + dy * dy > r2) {
                        continue;
                    }
                    const int nx = x + dx;
                    if (nx < 0 || nx >= w) {
                        if (!dilate) {
                            out_val = 0;
                            done = true;
                            break;
                        }
                        continue;
                    }
                    const std::uint8_t v = src[static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                               static_cast<std::size_t>(nx)];
                    if (v == 255) {
                        continue;
                    }
                    if (dilate && v == 1) {
                        out_val = 1;
                        done = true;
                        break;
                    }
                    if (!dilate && v == 0) {
                        out_val = 0;
                        done = true;
                        break;
                    }
                }
            }
            dst[idx] = out_val;
        }
    }
}

void morph_open_close(std::vector<std::uint8_t>& mask, int w, int h, int radius) {
    if (radius <= 0) {
        return;
    }
    std::vector<std::uint8_t> tmp(mask.size(), 0);
    binary_morph_pass(mask, tmp, w, h, radius, false);
    binary_morph_pass(tmp, mask, w, h, radius, true);
    binary_morph_pass(mask, tmp, w, h, radius, true);
    binary_morph_pass(tmp, mask, w, h, radius, false);
}

void run_kmeans_features(const std::vector<std::uint8_t>& r_band,
                         const std::vector<std::uint8_t>& g_band,
                         const std::vector<std::uint8_t>& b_band,
                         const std::vector<std::uint8_t>& valid_mask,
                         std::vector<std::uint8_t>& out_mask,
                         int w,
                         int h,
                         int k,
                         int max_iters,
                         std::uint64_t seed,
                         std::stop_token st) {
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    out_mask.assign(n, 255);

    struct Feat {
        float r, g, b, grad;
    };

    std::vector<std::size_t> valid_indices;
    valid_indices.reserve(n / 2);
    std::vector<Feat> feats(n);

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(x);
            if (valid_mask[idx] == 0) {
                continue;
            }
            const float rf = static_cast<float>(r_band[idx]) / 255.0f;
            const float gf = static_cast<float>(g_band[idx]) / 255.0f;
            const float bf = static_cast<float>(b_band[idx]) / 255.0f;
            const float luma = 0.2126f * rf + 0.7152f * gf + 0.0722f * bf;

            float grad = 0.0f;
            if (x + 1 < w && valid_mask[idx + 1] != 0) {
                const float l2 = (0.2126f * r_band[idx + 1] + 0.7152f * g_band[idx + 1] + 0.0722f * b_band[idx + 1]) / 255.0f;
                grad += std::abs(luma - l2);
            }
            if (y + 1 < h && valid_mask[idx + static_cast<std::size_t>(w)] != 0) {
                const std::size_t dn = idx + static_cast<std::size_t>(w);
                const float l2 = (0.2126f * r_band[dn] + 0.7152f * g_band[dn] + 0.0722f * b_band[dn]) / 255.0f;
                grad += std::abs(luma - l2);
            }
            feats[idx] = Feat{rf, gf, bf, std::min(1.0f, grad * 2.0f)};
            valid_indices.push_back(idx);
        }
    }

    if (valid_indices.empty()) {
        return;
    }

    const auto sq_dist = [](const Feat& a, const Feat& b) noexcept -> float {
        const float dr = a.r - b.r;
        const float dg = a.g - b.g;
        const float db = a.b - b.b;
        const float dgr = a.grad - b.grad;
        return dr * dr + dg * dg + db * db + 0.5f * dgr * dgr;
    };

    const std::size_t stride = std::max<std::size_t>(1, valid_indices.size() / 50000);
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<std::size_t> dist(0, valid_indices.size() - 1);

    std::vector<Feat> centroids;
    centroids.reserve(static_cast<std::size_t>(k));
    centroids.push_back(feats[valid_indices[dist(rng)]]);

    for (int c = 1; c < k; ++c) {
        float best_d = -1.0f;
        std::size_t best_idx = valid_indices[0];
        for (std::size_t i = 0; i < valid_indices.size(); i += stride) {
            const std::size_t idx = valid_indices[i];
            float min_d = std::numeric_limits<float>::max();
            for (const auto& cent : centroids) {
                min_d = std::min(min_d, sq_dist(feats[idx], cent));
            }
            if (min_d > best_d) {
                best_d = min_d;
                best_idx = idx;
            }
        }
        centroids.push_back(feats[best_idx]);
    }

    std::vector<Feat> accum(static_cast<std::size_t>(k));
    std::vector<std::size_t> counts(static_cast<std::size_t>(k));

    for (int iter = 0; iter < max_iters; ++iter) {
        if (st.stop_requested()) {
            return;
        }
        std::fill(accum.begin(), accum.end(), Feat{0, 0, 0, 0});
        std::fill(counts.begin(), counts.end(), 0);

        for (const std::size_t idx : valid_indices) {
            const Feat& f = feats[idx];
            int best_c = 0;
            float best_d = sq_dist(f, centroids[0]);
            for (int c = 1; c < k; ++c) {
                const float d = sq_dist(f, centroids[static_cast<std::size_t>(c)]);
                if (d < best_d) {
                    best_d = d;
                    best_c = c;
                }
            }
            out_mask[idx] = static_cast<std::uint8_t>(best_c);
            auto& ac = accum[static_cast<std::size_t>(best_c)];
            ac.r += f.r;
            ac.g += f.g;
            ac.b += f.b;
            ac.grad += f.grad;
            counts[static_cast<std::size_t>(best_c)]++;
        }

        for (int c = 0; c < k; ++c) {
            const auto cnt = counts[static_cast<std::size_t>(c)];
            if (cnt > 0) {
                const float inv = 1.0f / static_cast<float>(cnt);
                centroids[static_cast<std::size_t>(c)] = Feat{
                    accum[static_cast<std::size_t>(c)].r * inv,
                    accum[static_cast<std::size_t>(c)].g * inv,
                    accum[static_cast<std::size_t>(c)].b * inv,
                    accum[static_cast<std::size_t>(c)].grad * inv,
                };
            }
        }
    }
}

struct KnnPrototype {
    std::uint8_t class_id = 0;
    std::array<float, 7> vec{}; // [r, g, b, luma, grad, glcm_contrast, nir]
};

std::array<float, 7> extract_pixel_feature(
    int x,
    int y,
    int w,
    int h,
    const std::vector<std::uint8_t>& r_band,
    const std::vector<std::uint8_t>& g_band,
    const std::vector<std::uint8_t>& b_band,
    const std::vector<std::uint8_t>& gray_band,
    const std::vector<std::uint8_t>& nir_band,
    const std::vector<std::uint8_t>& valid_mask,
    bool has_nir,
    bool use_glcm) {
    const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                            static_cast<std::size_t>(x);
    const float rf = static_cast<float>(r_band[idx]) / 255.0f;
    const float gf = static_cast<float>(g_band[idx]) / 255.0f;
    const float bf = static_cast<float>(b_band[idx]) / 255.0f;
    const float lf = static_cast<float>(gray_band[idx]) / 255.0f;

    float grad = 0.0f;
    if (x + 1 < w && valid_mask[idx + 1] != 0) {
        grad += std::abs(lf - static_cast<float>(gray_band[idx + 1]) / 255.0f);
    }
    if (y + 1 < h && valid_mask[idx + static_cast<std::size_t>(w)] != 0) {
        grad += std::abs(lf - static_cast<float>(gray_band[idx + static_cast<std::size_t>(w)]) / 255.0f);
    }

    float glcm_c = 0.0f;
    if (use_glcm) {
        const auto gf_tex = compute_glcm_window(gray_band, valid_mask, w, h, x, y, 2);
        glcm_c = std::min(1.0f, gf_tex.contrast / 25.0f);
    }

    const float nirf = has_nir ? (static_cast<float>(nir_band[idx]) / 255.0f) : 0.0f;
    return {rf, gf, bf, lf, std::min(1.0f, grad * 2.0f), glcm_c, nirf};
}

Result<void> run_supervised_knn(
    const ClassifyOptions& options,
    int w,
    int h,
    bool has_gt,
    const std::array<double, 6>& gt,
    const std::vector<std::uint8_t>& r_band,
    const std::vector<std::uint8_t>& g_band,
    const std::vector<std::uint8_t>& b_band,
    const std::vector<std::uint8_t>& nir_band,
    const std::vector<std::uint8_t>& valid_mask,
    std::vector<std::uint8_t>& out_mask,
    core::ExecutionManifest& manifest) {
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<std::uint8_t> gray_band(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        gray_band[i] = static_cast<std::uint8_t>(std::lround(
            0.2126 * r_band[i] + 0.7152 * g_band[i] + 0.0722 * b_band[i]));
    }

    const bool has_nir = !nir_band.empty();
    bool use_glcm = options.use_glcm;
    std::vector<KnnPrototype> prototypes;

    if (options.model_in_path) {
        auto valid_m = core::validate_input_path(*options.model_in_path, options.allowed_root);
        if (!valid_m) return std::unexpected(valid_m.error());
        auto mref = core::make_artifact_ref("input_model", *valid_m);
        if (mref) manifest.inputs.push_back(std::move(*mref));

        std::ifstream mf(*valid_m);
        if (!mf.is_open()) {
            return make_error(ErrorCode::IoError, "Cannot open input model JSON");
        }
        nlohmann::json mj = nlohmann::json::parse(mf);
        if (mj.value("model_type", "") != "gisk_knn_v1") {
            return make_error(ErrorCode::UnsupportedFormat, "Unsupported model_type");
        }
        if (mj.value("has_nir", false) && !has_nir) {
            return make_error(ErrorCode::InvalidArgument, "Model requires NIR band");
        }
        use_glcm = mj.value("use_glcm", false);
        for (const auto& p : mj.at("prototypes")) {
            KnnPrototype kp;
            kp.class_id = static_cast<std::uint8_t>(p.at("class_id").get<int>());
            const auto& fv = p.at("features");
            for (std::size_t i = 0; i < std::min<std::size_t>(7, fv.size()); ++i) {
                kp.vec[i] = fv[i].get<float>();
            }
            prototypes.push_back(kp);
        }
    } else {
        if (options.training_samples.empty()) {
            return make_error(ErrorCode::InvalidArgument,
                              "supervised_knn requires training_samples or model_in_path");
        }
        std::array<double, 6> inv_gt{};
        const bool inv_ok = has_gt && (GDALInvGeoTransform(const_cast<double*>(gt.data()), inv_gt.data()) != 0);

        for (const auto& s : options.training_samples) {
            int cx = s.col;
            int cy = s.row;
            if (cx < 0 || cy < 0) {
                if (!inv_ok) {
                    return make_error(ErrorCode::MissingSpatialReference,
                                      "GeoTransform required to map (x,y) training samples to pixels");
                }
                cx = static_cast<int>(std::floor(inv_gt[0] + inv_gt[1] * s.x + inv_gt[2] * s.y));
                cy = static_cast<int>(std::floor(inv_gt[3] + inv_gt[4] * s.x + inv_gt[5] * s.y));
            }
            if (cx < 0 || cx >= w || cy < 0 || cy >= h) {
                continue;
            }
            const std::size_t idx = static_cast<std::size_t>(cy) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(cx);
            if (valid_mask[idx] == 0) {
                continue;
            }
            prototypes.push_back(KnnPrototype{
                .class_id = s.class_id,
                .vec = extract_pixel_feature(cx, cy, w, h, r_band, g_band, b_band,
                                             gray_band, nir_band, valid_mask, has_nir, use_glcm),
            });
        }
    }

    if (prototypes.empty()) {
        return make_error(ErrorCode::InvalidArgument, "No valid training prototypes in raster bounds");
    }

    if (options.model_out_path) {
        nlohmann::json protos_json = nlohmann::json::array();
        for (const auto& kp : prototypes) {
            protos_json.push_back({
                {"class_id", kp.class_id},
                {"features", kp.vec},
            });
        }
        nlohmann::json model_doc{
            {"model_type", "gisk_knn_v1"},
            {"gisk_version", kVersion},
            {"use_glcm", use_glcm},
            {"has_nir", has_nir},
            {"k", std::clamp(options.knn_k, 1, 25)},
            {"prototypes", std::move(protos_json)},
        };
        std::ofstream mf(*options.model_out_path, std::ios::trunc);
        if (!mf.is_open()) {
            return make_error(ErrorCode::IoError, "Cannot write model_out_path");
        }
        mf << model_doc.dump(2) << '\n';
        mf.close();
        if (auto mref = core::make_artifact_ref("output_model", *options.model_out_path)) {
            manifest.outputs.push_back(std::move(*mref));
        }
    }

    const int k = std::min<int>(std::clamp(options.knn_k, 1, 25), static_cast<int>(prototypes.size()));
    std::vector<std::pair<float, std::uint8_t>> dists(prototypes.size());

    out_mask.assign(n, 255);
    for (int y = 0; y < h; ++y) {
        if (options.stop_token.stop_requested()) {
            return make_error(ErrorCode::InternalError, "Operation cancelled");
        }
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(x);
            if (valid_mask[idx] == 0) {
                continue;
            }
            const auto fv = extract_pixel_feature(x, y, w, h, r_band, g_band, b_band,
                                                  gray_band, nir_band, valid_mask, has_nir, use_glcm);
            for (std::size_t p = 0; p < prototypes.size(); ++p) {
                float d2 = 0.0f;
                for (std::size_t j = 0; j < 7; ++j) {
                    const float diff = fv[j] - prototypes[p].vec[j];
                    d2 += diff * diff;
                }
                dists[p] = {d2, prototypes[p].class_id};
            }
            std::partial_sort(dists.begin(), dists.begin() + k, dists.end(),
                              [](const auto& a, const auto& b) { return a.first < b.first; });

            std::flat_map<std::uint8_t, float> votes;
            for (int i = 0; i < k; ++i) {
                const float weight = 1.0f / (dists[static_cast<std::size_t>(i)].first + 1e-5f);
                votes[dists[static_cast<std::size_t>(i)].second] += weight;
            }
            std::uint8_t best_cls = dists[0].second;
            float best_w = -1.0f;
            for (const auto& [cls, w_sum] : votes) {
                if (w_sum > best_w) {
                    best_w = w_sum;
                    best_cls = cls;
                }
            }
            out_mask[idx] = best_cls;
        }
    }
    return {};
}

} // namespace

nlohmann::json ClassifyResult::to_json() const {
    return {
        {"output_mask_path", output_mask_path},
        {"method", method},
        {"width", width},
        {"height", height},
        {"valid_pixels", valid_pixels},
        {"nodata_pixels", nodata_pixels},
        {"positive_pixels", positive_pixels},
        {"positive_fraction", positive_fraction},
        {"srs_authority", srs.authority.value_or("")},
        {"manifest", manifest.to_json()},
    };
}

Result<ClassifyResult> classify_raster(
    const std::filesystem::path& input_raster,
    const std::filesystem::path& output_mask,
    const ClassifyOptions& options) {
    core::ensure_gdal_registered();
    const auto t_start = std::chrono::steady_clock::now();

    core::ExecutionManifest manifest;
    manifest.operation = "classify_raster";
    manifest.gisk_version = std::string(kVersion);
    manifest.gdal_version = std::string(gdal_version());
    manifest.timestamp_utc = core::current_utc_iso8601();
    manifest.parameters.emplace("method", std::string(to_string(options.method)));
    manifest.parameters.emplace("spectral_index", options.spectral_index);
    manifest.parameters.emplace("index_threshold", std::format("{:.4f}", options.index_threshold));
    manifest.parameters.emplace("exg_threshold", std::format("{:.4f}", options.exg_threshold));
    manifest.parameters.emplace("ngrdi_threshold", std::format("{:.4f}", options.ngrdi_threshold));
    manifest.parameters.emplace("morph_radius", std::to_string(options.morph_radius));
    manifest.parameters.emplace("nir_band", std::to_string(options.nir_band));
    manifest.parameters.emplace("clusters", std::to_string(options.clusters));
    manifest.parameters.emplace("seed", std::to_string(options.seed));

    auto valid_in = core::validate_input_path(input_raster, options.allowed_root);
    if (!valid_in) {
        return std::unexpected(valid_in.error());
    }
    auto valid_out = core::validate_output_path(output_mask, options.allowed_root);
    if (!valid_out) {
        return std::unexpected(valid_out.error());
    }

    auto in_ref = core::make_artifact_ref("input_orthophoto", *valid_in);
    if (!in_ref) {
        return std::unexpected(in_ref.error());
    }
    manifest.inputs.push_back(std::move(*in_ref));

    core::UniqueDataset in_ds(static_cast<GDALDataset*>(
        GDALOpenEx(valid_in->c_str(), GDAL_OF_RASTER | GDAL_OF_READONLY,
                   nullptr, nullptr, nullptr)));
    if (!in_ds) {
        return make_error(ErrorCode::UnsupportedFormat,
                          std::format("Failed to open input raster: {}", valid_in->string()));
    }

    const int w = in_ds->GetRasterXSize();
    const int h = in_ds->GetRasterYSize();
    const auto total_pixels = static_cast<std::uint64_t>(w) * static_cast<std::uint64_t>(h);
    if (total_pixels > options.max_pixels) {
        return make_error(ErrorCode::ResourceLimitExceeded,
                          std::format("Raster pixel count ({}) exceeds limit ({})",
                                      total_pixels, options.max_pixels));
    }

    if (in_ds->GetRasterCount() < 3) {
        return make_error(ErrorCode::UnsupportedFormat,
                          std::format("Expected at least 3 RGB bands, found {}", in_ds->GetRasterCount()));
    }
    if (options.nir_band > 0 && options.nir_band > in_ds->GetRasterCount()) {
        return make_error(ErrorCode::InvalidArgument,
                          std::format("nir_band {} exceeds raster band count {}",
                                      options.nir_band, in_ds->GetRasterCount()));
    }

    const OGRSpatialReference* src_srs = in_ds->GetSpatialRef();
    const auto srs_info = core::extract_spatial_ref(src_srs);
    if (!srs_info.has_crs) {
        return make_error(ErrorCode::MissingSpatialReference,
                          "Input raster has no spatial reference system; cannot classify");
    }

    std::array<double, 6> gt{};
    const bool has_gt = (in_ds->GetGeoTransform(gt.data()) == CE_None);

    if (options.stop_token.stop_requested()) {
        return make_error(ErrorCode::InternalError, "Operation cancelled");
    }

    std::vector<std::uint8_t> r_buf(total_pixels);
    std::vector<std::uint8_t> g_buf(total_pixels);
    std::vector<std::uint8_t> b_buf(total_pixels);
    std::vector<std::uint8_t> nir_buf;
    std::vector<std::uint8_t> valid_buf(total_pixels, 1);

    auto read_band = [&](int idx, std::vector<std::uint8_t>& dst) -> Result<void> {
        GDALRasterBand* band = in_ds->GetRasterBand(idx);
        if (band == nullptr) {
            return make_error(ErrorCode::GdalError, std::format("Missing band {}", idx));
        }
        if (band->RasterIO(GF_Read, 0, 0, w, h, dst.data(), w, h, GDT_Byte, 0, 0) != CE_None) {
            return make_error(ErrorCode::GdalError, std::format("Failed reading band {}", idx));
        }
        return {};
    };

    if (auto res = read_band(1, r_buf); !res) return std::unexpected(res.error());
    if (auto res = read_band(2, g_buf); !res) return std::unexpected(res.error());
    if (auto res = read_band(3, b_buf); !res) return std::unexpected(res.error());
    if (options.nir_band > 0) {
        nir_buf.resize(total_pixels);
        if (auto res = read_band(options.nir_band, nir_buf); !res) return std::unexpected(res.error());
    }

    if (GDALRasterBand* mask_band = in_ds->GetRasterBand(1)->GetMaskBand(); mask_band != nullptr) {
        if (mask_band->RasterIO(GF_Read, 0, 0, w, h, valid_buf.data(), w, h, GDT_Byte, 0, 0) != CE_None) {
            std::fill(valid_buf.begin(), valid_buf.end(), 1);
        }
    }

    if (options.stop_token.stop_requested()) {
        return make_error(ErrorCode::InternalError, "Operation cancelled");
    }

    std::vector<std::uint8_t> out_mask(total_pixels, 255);
    std::uint64_t valid_count = 0;
    std::uint64_t nodata_count = 0;

    if (options.method == ClassifyMethod::ArborealExG || options.method == ClassifyMethod::SpectralIndex) {
        const bool is_generic_idx = (options.method == ClassifyMethod::SpectralIndex);
        if (is_generic_idx && (options.spectral_index == "ndvi" || options.spectral_index == "ndwi") &&
            options.nir_band <= 0) {
            return make_error(ErrorCode::InvalidArgument,
                              std::format("Spectral index '{}' requires nir_band > 0", options.spectral_index));
        }
        for (std::size_t i = 0; i < total_pixels; ++i) {
            if (valid_buf[i] == 0) {
                out_mask[i] = 255;
                nodata_count++;
                continue;
            }
            const double r = static_cast<double>(r_buf[i]);
            const double g = static_cast<double>(g_buf[i]);
            const double b = static_cast<double>(b_buf[i]);
            const double nir = nir_buf.empty() ? 0.0 : static_cast<double>(nir_buf[i]);
            const double luma = 0.2126 * r + 0.7152 * g + 0.0722 * b;

            if (luma < options.min_luma) {
                out_mask[i] = 0;
                valid_count++;
                continue;
            }

            if (is_generic_idx) {
                const double val = compute_spectral_index(options.spectral_index, r, g, b, nir);
                out_mask[i] = (val >= options.index_threshold) ? 1 : 0;
            } else {
                const double exg = compute_spectral_index("exg", r, g, b);
                const double ngrdi = compute_spectral_index("ngrdi", r, g, b);
                out_mask[i] = (exg >= options.exg_threshold && ngrdi >= options.ngrdi_threshold) ? 1 : 0;
            }
            valid_count++;
        }

        const int clamped_radius = std::clamp(options.morph_radius, 0, 5);
        if (clamped_radius > 0 && !options.stop_token.stop_requested()) {
            morph_open_close(out_mask, w, h, clamped_radius);
        }
    } else if (options.method == ClassifyMethod::SupervisedKnn) {
        if (auto res = run_supervised_knn(options, w, h, has_gt, gt, r_buf, g_buf, b_buf,
                                          nir_buf, valid_buf, out_mask, manifest);
            !res) {
            return std::unexpected(res.error());
        }
        for (std::size_t i = 0; i < total_pixels; ++i) {
            if (out_mask[i] == 255) nodata_count++;
            else valid_count++;
        }
    } else {
        const int k = std::clamp(options.clusters, 2, 16);
        run_kmeans_features(r_buf, g_buf, b_buf, valid_buf, out_mask,
                            w, h, k, options.kmeans_iterations, options.seed, options.stop_token);
        for (std::size_t i = 0; i < total_pixels; ++i) {
            if (out_mask[i] == 255) {
                nodata_count++;
            } else {
                valid_count++;
            }
        }
    }

    if (options.stop_token.stop_requested()) {
        return make_error(ErrorCode::InternalError, "Operation cancelled");
    }

    std::uint64_t positive_count = 0;
    for (const std::uint8_t v : out_mask) {
        if (v == 1) {
            positive_count++;
        }
    }

    if (valid_out->has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(valid_out->parent_path(), ec);
    }

    GDALDriver* gtiff_drv = GetGDALDriverManager()->GetDriverByName("GTiff");
    if (gtiff_drv == nullptr) {
        return make_error(ErrorCode::InternalError, "GDAL GTiff driver unavailable");
    }

    char* create_opts[] = {
        const_cast<char*>("COMPRESS=DEFLATE"),
        const_cast<char*>("TILED=YES"),
        nullptr
    };

    core::UniqueDataset out_ds(
        gtiff_drv->Create(valid_out->c_str(), w, h, 1, GDT_Byte, create_opts));
    if (!out_ds) {
        return make_error(ErrorCode::IoError,
                          std::format("Failed to create output mask GeoTIFF: {}", valid_out->string()));
    }

    if (has_gt) {
        out_ds->SetGeoTransform(gt.data());
    }
    out_ds->SetSpatialRef(src_srs);

    GDALRasterBand* out_band = out_ds->GetRasterBand(1);
    out_band->SetNoDataValue(255.0);
    if (out_band->RasterIO(GF_Write, 0, 0, w, h, out_mask.data(), w, h, GDT_Byte, 0, 0) != CE_None) {
        return make_error(ErrorCode::GdalError, "Failed writing classified mask pixels");
    }

    out_ds.reset();

    auto out_ref = core::make_artifact_ref("output_thematic_mask", *valid_out);
    if (!out_ref) {
        return std::unexpected(out_ref.error());
    }
    manifest.outputs.push_back(std::move(*out_ref));
    manifest.epistemic_notes.push_back(
        "Experimental computational classification of candidate thematic classes; "
        "does not establish ecological or scientific identity without independent validation.");

    const auto t_end = std::chrono::steady_clock::now();
    manifest.duration_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
    manifest.success = true;

    return ClassifyResult{
        .output_mask_path = valid_out->string(),
        .method = std::string(to_string(options.method)),
        .width = w,
        .height = h,
        .valid_pixels = valid_count,
        .nodata_pixels = nodata_count,
        .positive_pixels = positive_count,
        .positive_fraction = valid_count > 0
            ? static_cast<double>(positive_count) / static_cast<double>(valid_count)
            : 0.0,
        .srs = srs_info,
        .manifest = std::move(manifest),
    };
}

ClassifyOptions classify_options_from_json(const nlohmann::json& j) {
    ClassifyOptions opts;
    const std::string m = j.value("method", "arboreal_exg");
    if (m == "unsupervised_kmeans") {
        opts.method = ClassifyMethod::UnsupervisedKMeans;
    } else if (m == "spectral_index") {
        opts.method = ClassifyMethod::SpectralIndex;
    } else if (m == "supervised_knn") {
        opts.method = ClassifyMethod::SupervisedKnn;
    } else {
        opts.method = ClassifyMethod::ArborealExG;
    }

    opts.spectral_index = j.value("spectral_index", "exg");
    opts.index_threshold = j.value("index_threshold", 0.08);
    opts.exg_threshold = j.value("exg_threshold", 0.08);
    opts.ngrdi_threshold = j.value("ngrdi_threshold", 0.0);
    opts.min_luma = j.value("min_luma", 15.0);
    opts.morph_radius = j.value("morph_radius", 1);
    opts.nir_band = j.value("nir_band", 0);
    opts.clusters = j.value("clusters", 3);
    opts.kmeans_iterations = j.value("kmeans_iterations", 20);
    opts.seed = j.value("seed", 42ULL);
    opts.knn_k = j.value("knn_k", 5);
    opts.use_glcm = j.value("use_glcm", false);

    if (j.contains("model_in_path") && j["model_in_path"].is_string()) {
        const auto s = j["model_in_path"].get<std::string>();
        if (!s.empty()) opts.model_in_path = s;
    }
    if (j.contains("model_out_path") && j["model_out_path"].is_string()) {
        const auto s = j["model_out_path"].get<std::string>();
        if (!s.empty()) opts.model_out_path = s;
    }
    if (j.contains("training_samples") && j["training_samples"].is_array()) {
        for (const auto& s : j["training_samples"]) {
            TrainingSample ts;
            ts.class_id = static_cast<std::uint8_t>(s.value("class_id", 1));
            ts.col = s.value("col", -1);
            ts.row = s.value("row", -1);
            ts.x = s.value("x", 0.0);
            ts.y = s.value("y", 0.0);
            opts.training_samples.push_back(ts);
        }
    }
    return opts;
}

} // namespace gisk::ops
