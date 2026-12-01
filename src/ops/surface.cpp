#include "gisk/ops/surface.hpp"
#include "gisk/core/integrity.hpp"
#include "gisk/core/raii.hpp"
#include "gisk/ops/geometry.hpp"
#include "gisk/version.hpp"

#include <cpl_conv.h>
#include <gdal_alg.h>
#include <gdal_priv.h>
#include <gdalwarper.h>
#include <ogrsf_frmts.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <vector>

namespace gisk::ops {

nlohmann::json RasterDiffResult::to_json() const {
    return {
        {"output_path", output_path},
        {"width", width},
        {"height", height},
        {"valid_pixels", valid_pixels},
        {"min_value", min_value},
        {"max_value", max_value},
        {"mean_value", mean_value},
        {"srs_authority", srs.authority.value_or("")},
        {"manifest", manifest.to_json()},
    };
}

nlohmann::json ZonalStatsResult::to_json() const {
    return {
        {"output_path", output_path},
        {"feature_count", feature_count},
        {"enriched_count", enriched_count},
        {"manifest", manifest.to_json()},
    };
}

Result<RasterDiffResult> raster_diff(
    const std::filesystem::path& raster_a,
    const std::filesystem::path& raster_b,
    const std::filesystem::path& output_raster,
    const RasterDiffOptions& options) {
    core::ensure_gdal_registered();
    const auto t_start = std::chrono::steady_clock::now();

    core::ExecutionManifest manifest;
    manifest.operation = "raster_diff";
    manifest.gisk_version = std::string(kVersion);
    manifest.gdal_version = std::string(gdal_version());
    manifest.timestamp_utc = core::current_utc_iso8601();
    manifest.parameters.emplace("band_a", std::to_string(options.band_a));
    manifest.parameters.emplace("band_b", std::to_string(options.band_b));
    if (options.clamp_min) {
        manifest.parameters.emplace("clamp_min", std::format("{}", *options.clamp_min));
    }

    auto va = core::validate_input_path(raster_a, options.allowed_root);
    if (!va) return std::unexpected(va.error());
    auto vb = core::validate_input_path(raster_b, options.allowed_root);
    if (!vb) return std::unexpected(vb.error());
    auto vout = core::validate_output_path(output_raster, options.allowed_root);
    if (!vout) return std::unexpected(vout.error());

    if (auto ref_a = core::make_artifact_ref("raster_a", *va)) manifest.inputs.push_back(std::move(*ref_a));
    if (auto ref_b = core::make_artifact_ref("raster_b", *vb)) manifest.inputs.push_back(std::move(*ref_b));

    core::UniqueDataset ds_a(static_cast<GDALDataset*>(
        GDALOpenEx(va->c_str(), GDAL_OF_RASTER | GDAL_OF_READONLY, nullptr, nullptr, nullptr)));
    core::UniqueDataset ds_b(static_cast<GDALDataset*>(
        GDALOpenEx(vb->c_str(), GDAL_OF_RASTER | GDAL_OF_READONLY, nullptr, nullptr, nullptr)));
    if (!ds_a || !ds_b) {
        return make_error(ErrorCode::UnsupportedFormat, "Failed to open input rasters");
    }

    const int w = ds_a->GetRasterXSize();
    const int h = ds_a->GetRasterYSize();
    const auto npix = static_cast<std::uint64_t>(w) * static_cast<std::uint64_t>(h);
    if (npix > options.max_pixels) {
        return make_error(ErrorCode::ResourceLimitExceeded, "Raster pixel count exceeds limit");
    }

    const OGRSpatialReference* srs_a = ds_a->GetSpatialRef();
    const auto srs_info = core::extract_spatial_ref(srs_a);
    if (!srs_info.has_crs || !core::are_spatial_refs_compatible(srs_a, ds_b->GetSpatialRef())) {
        return make_error(ErrorCode::MissingSpatialReference,
                          "Both rasters must have compatible spatial reference systems");
    }

    std::array<double, 6> gt_a{};
    std::array<double, 6> gt_b{};
    if (ds_a->GetGeoTransform(gt_a.data()) != CE_None ||
        ds_b->GetGeoTransform(gt_b.data()) != CE_None) {
        return make_error(ErrorCode::AlignmentMismatch, "Both rasters must have geotransforms");
    }

    std::vector<float> buf_a(npix);
    std::vector<float> buf_b(npix);
    std::vector<std::uint8_t> mask_a(npix, 1);
    std::vector<std::uint8_t> mask_b(npix, 1);

    GDALRasterBand* band_a = ds_a->GetRasterBand(options.band_a);
    GDALRasterBand* band_b = ds_b->GetRasterBand(options.band_b);
    if (band_a == nullptr || band_b == nullptr) {
        return make_error(ErrorCode::InvalidArgument, "Invalid band index");
    }

    if (band_a->RasterIO(GF_Read, 0, 0, w, h, buf_a.data(), w, h, GDT_Float32, 0, 0) != CE_None) {
        return make_error(ErrorCode::GdalError, "Failed reading raster_a");
    }
    if (GDALRasterBand* ma = band_a->GetMaskBand(); ma != nullptr) {
        ma->RasterIO(GF_Read, 0, 0, w, h, mask_a.data(), w, h, GDT_Byte, 0, 0);
    }

    bool same_grid = (ds_b->GetRasterXSize() == w && ds_b->GetRasterYSize() == h);
    if (same_grid) {
        for (std::size_t i = 0; i < 6; ++i) {
            if (std::abs(gt_a[i] - gt_b[i]) > 1e-6) {
                same_grid = false;
                break;
            }
        }
    }

    if (same_grid) {
        if (band_b->RasterIO(GF_Read, 0, 0, w, h, buf_b.data(), w, h, GDT_Float32, 0, 0) != CE_None) {
            return make_error(ErrorCode::GdalError, "Failed reading raster_b");
        }
        if (GDALRasterBand* mb = band_b->GetMaskBand(); mb != nullptr) {
            mb->RasterIO(GF_Read, 0, 0, w, h, mask_b.data(), w, h, GDT_Byte, 0, 0);
        }
    } else {
        // Align raster_b onto raster_a's grid via GDALWarp into an in-memory MEM dataset
        GDALDriver* mem_drv = GetGDALDriverManager()->GetDriverByName("MEM");
        core::UniqueDataset warped_b(mem_drv->Create("", w, h, 1, GDT_Float32, nullptr));
        warped_b->SetGeoTransform(gt_a.data());
        warped_b->SetSpatialRef(srs_a);
        GDALRasterBand* wb_band = warped_b->GetRasterBand(1);
        wb_band->SetNoDataValue(options.output_nodata);
        wb_band->Fill(options.output_nodata);

        char* wkt_ptr = nullptr;
        srs_a->exportToWkt(&wkt_ptr);
        const CPLErr werr = GDALReprojectImage(
            ds_b.get(), wkt_ptr,
            warped_b.get(), wkt_ptr,
            GRA_Bilinear, 0.0, 0.125, nullptr, nullptr, nullptr);
        CPLFree(wkt_ptr);
        if (werr != CE_None) {
            return make_error(ErrorCode::GdalError, "Failed aligning raster_b to raster_a grid");
        }
        if (wb_band->RasterIO(GF_Read, 0, 0, w, h, buf_b.data(), w, h, GDT_Float32, 0, 0) != CE_None) {
            return make_error(ErrorCode::GdalError, "Failed reading aligned raster_b");
        }
        for (std::size_t i = 0; i < npix; ++i) {
            if (buf_b[i] == options.output_nodata || std::isnan(buf_b[i])) {
                mask_b[i] = 0;
            }
        }
    }

    int has_nd_a = 0;
    const double nd_a = band_a->GetNoDataValue(&has_nd_a);
    int has_nd_b = 0;
    const double nd_b = band_b->GetNoDataValue(&has_nd_b);

    std::vector<float> out_buf(npix, options.output_nodata);
    std::uint64_t valid_cnt = 0;
    double mn = std::numeric_limits<double>::max();
    double mx = std::numeric_limits<double>::lowest();
    double sum = 0.0;

    for (std::size_t i = 0; i < npix; ++i) {
        if (mask_a[i] == 0 || mask_b[i] == 0 ||
            std::isnan(buf_a[i]) || std::isnan(buf_b[i]) ||
            (has_nd_a != 0 && static_cast<double>(buf_a[i]) == nd_a) ||
            (has_nd_b != 0 && static_cast<double>(buf_b[i]) == nd_b)) {
            continue;
        }
        double diff = static_cast<double>(buf_a[i]) - static_cast<double>(buf_b[i]);
        if (options.clamp_min && diff < *options.clamp_min) {
            diff = *options.clamp_min;
        }
        out_buf[i] = static_cast<float>(diff);
        mn = std::min(mn, diff);
        mx = std::max(mx, diff);
        sum += diff;
        valid_cnt++;
    }

    if (vout->has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(vout->parent_path(), ec);
    }

    GDALDriver* gtiff_drv = GetGDALDriverManager()->GetDriverByName("GTiff");
    char* create_opts[] = {
        const_cast<char*>("COMPRESS=DEFLATE"),
        const_cast<char*>("TILED=YES"),
        nullptr
    };
    core::UniqueDataset out_ds(gtiff_drv->Create(vout->c_str(), w, h, 1, GDT_Float32, create_opts));
    if (!out_ds) {
        return make_error(ErrorCode::IoError, "Failed to create output raster_diff GeoTIFF");
    }
    out_ds->SetGeoTransform(gt_a.data());
    out_ds->SetSpatialRef(srs_a);
    GDALRasterBand* out_band = out_ds->GetRasterBand(1);
    out_band->SetNoDataValue(options.output_nodata);
    if (out_band->RasterIO(GF_Write, 0, 0, w, h, out_buf.data(), w, h, GDT_Float32, 0, 0) != CE_None) {
        return make_error(ErrorCode::GdalError, "Failed writing raster_diff output");
    }
    out_ds.reset();

    if (auto ref_out = core::make_artifact_ref("output_raster", *vout)) {
        manifest.outputs.push_back(std::move(*ref_out));
    }
    const auto t_end = std::chrono::steady_clock::now();
    manifest.duration_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
    manifest.success = true;

    return RasterDiffResult{
        .output_path = vout->string(),
        .width = w,
        .height = h,
        .valid_pixels = valid_cnt,
        .min_value = valid_cnt > 0 ? mn : 0.0,
        .max_value = valid_cnt > 0 ? mx : 0.0,
        .mean_value = valid_cnt > 0 ? (sum / static_cast<double>(valid_cnt)) : 0.0,
        .srs = srs_info,
        .manifest = std::move(manifest),
    };
}

Result<ZonalStatsResult> zonal_stats(
    const std::filesystem::path& input_vector,
    const std::filesystem::path& value_raster,
    const std::filesystem::path& output_vector,
    const ZonalStatsOptions& options) {
    core::ensure_gdal_registered();
    const auto t_start = std::chrono::steady_clock::now();

    core::ExecutionManifest manifest;
    manifest.operation = "zonal_stats";
    manifest.gisk_version = std::string(kVersion);
    manifest.gdal_version = std::string(gdal_version());
    manifest.timestamp_utc = core::current_utc_iso8601();
    manifest.parameters.emplace("band_index", std::to_string(options.band_index));
    manifest.parameters.emplace("field_prefix", options.field_prefix);

    auto vin = core::validate_input_path(input_vector, options.allowed_root);
    if (!vin) return std::unexpected(vin.error());
    auto vras = core::validate_input_path(value_raster, options.allowed_root);
    if (!vras) return std::unexpected(vras.error());
    auto vout = core::validate_output_path(output_vector, options.allowed_root);
    if (!vout) return std::unexpected(vout.error());

    if (auto r1 = core::make_artifact_ref("input_vector", *vin)) manifest.inputs.push_back(std::move(*r1));
    if (auto r2 = core::make_artifact_ref("value_raster", *vras)) manifest.inputs.push_back(std::move(*r2));

    core::UniqueDataset vec_ds(static_cast<GDALDataset*>(
        GDALOpenEx(vin->c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY, nullptr, nullptr, nullptr)));
    core::UniqueDataset ras_ds(static_cast<GDALDataset*>(
        GDALOpenEx(vras->c_str(), GDAL_OF_RASTER | GDAL_OF_READONLY, nullptr, nullptr, nullptr)));
    if (!vec_ds || !ras_ds) {
        return make_error(ErrorCode::UnsupportedFormat, "Failed opening input vector or value raster");
    }

    OGRLayer* src_layer = options.layer_name.empty()
        ? vec_ds->GetLayer(0)
        : vec_ds->GetLayerByName(options.layer_name.c_str());
    if (src_layer == nullptr) {
        return make_error(ErrorCode::InvalidArgument, "Vector layer not found");
    }

    const OGRSpatialReference* vec_srs = src_layer->GetSpatialRef();
    const OGRSpatialReference* ras_srs = ras_ds->GetSpatialRef();
    if (!core::are_spatial_refs_compatible(vec_srs, ras_srs)) {
        return make_error(ErrorCode::AlignmentMismatch,
                          "Vector layer and value raster must share a compatible CRS");
    }

    std::array<double, 6> gt{};
    std::array<double, 6> inv_gt{};
    if (ras_ds->GetGeoTransform(gt.data()) != CE_None ||
        GDALInvGeoTransform(gt.data(), inv_gt.data()) == 0) {
        return make_error(ErrorCode::AlignmentMismatch, "Value raster must have an invertible GeoTransform");
    }

    GDALRasterBand* band = ras_ds->GetRasterBand(options.band_index);
    if (band == nullptr) {
        return make_error(ErrorCode::InvalidArgument, "Invalid raster band index");
    }
    int has_nd = 0;
    const double nodata = band->GetNoDataValue(&has_nd);
    const int rw = ras_ds->GetRasterXSize();
    const int rh = ras_ds->GetRasterYSize();

    GDALDriver* out_drv = GetGDALDriverManager()->GetDriverByName("GPKG");
    if (std::filesystem::exists(*vout)) {
        out_drv->Delete(vout->c_str());
    }
    if (vout->has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(vout->parent_path(), ec);
    }

    core::UniqueDataset out_ds(out_drv->Create(vout->c_str(), 0, 0, 0, GDT_Unknown, nullptr));
    if (!out_ds) {
        return make_error(ErrorCode::IoError, "Failed creating output GeoPackage");
    }

    OGRLayer* out_layer = out_ds->CopyLayer(src_layer, src_layer->GetName(), nullptr);
    if (out_layer == nullptr) {
        return make_error(ErrorCode::GdalError, "Failed copying vector layer");
    }

    const std::string f_mean = options.field_prefix + "_mean";
    const std::string f_std = options.field_prefix + "_stddev";
    const std::string f_min = options.field_prefix + "_min";
    const std::string f_max = options.field_prefix + "_max";
    const std::string f_cnt = options.field_prefix + "_pixels";

    auto add_field = [&](const std::string& name, OGRFieldType t) {
        if (out_layer->FindFieldIndex(name.c_str(), TRUE) < 0) {
            OGRFieldDefn fd(name.c_str(), t);
            out_layer->CreateField(&fd);
        }
    };
    add_field(f_mean, OFTReal);
    add_field(f_std, OFTReal);
    add_field(f_min, OFTReal);
    add_field(f_max, OFTReal);
    add_field(f_cnt, OFTInteger64);
    if (options.compute_shape_index) {
        add_field("shape_index", OFTReal);
    }

    GDALDriver* mem_drv = GetGDALDriverManager()->GetDriverByName("MEM");
    ZonalStatsResult result;
    result.output_path = vout->string();

    const bool in_tx = (out_ds->StartTransaction() == OGRERR_NONE);
    out_layer->ResetReading();
    while (true) {
        if (options.stop_token.stop_requested()) {
            if (in_tx) out_ds->RollbackTransaction();
            return make_error(ErrorCode::InternalError, "Operation cancelled");
        }
        core::UniqueFeature feat(out_layer->GetNextFeature());
        if (!feat) break;
        result.feature_count++;

        OGRGeometry* geom = feat->GetGeometryRef();
        if (geom == nullptr || geom->IsEmpty()) continue;

        if (options.compute_shape_index) {
            auto area = calculate_area(*geom, vec_srs);
            auto perim = calculate_perimeter(*geom, vec_srs);
            if (area && perim && area->value > 0.0) {
                const double si = perim->value / (2.0 * std::sqrt(M_PI * area->value));
                feat->SetField("shape_index", si);
            }
        }

        OGREnvelope env;
        geom->getEnvelope(&env);
        const auto to_px = [&](double mx, double my) -> std::pair<double, double> {
            return {
                inv_gt[0] + inv_gt[1] * mx + inv_gt[2] * my,
                inv_gt[3] + inv_gt[4] * mx + inv_gt[5] * my,
            };
        };
        const auto p0 = to_px(env.MinX, env.MaxY);
        const auto p1 = to_px(env.MaxX, env.MinY);
        const int x0 = std::clamp(static_cast<int>(std::floor(std::min(p0.first, p1.first))), 0, rw - 1);
        const int x1 = std::clamp(static_cast<int>(std::ceil(std::max(p0.first, p1.first))), 0, rw);
        const int y0 = std::clamp(static_cast<int>(std::floor(std::min(p0.second, p1.second))), 0, rh - 1);
        const int y1 = std::clamp(static_cast<int>(std::ceil(std::max(p0.second, p1.second))), 0, rh);
        const int ww = x1 - x0;
        const int hh = y1 - y0;
        if (ww <= 0 || hh <= 0) continue;

        // Rasterize this single geometry into a tiny MEM mask matching window [x0, y0, ww, hh]
        core::UniqueDataset mask_ds(mem_drv->Create("", ww, hh, 1, GDT_Byte, nullptr));
        std::array<double, 6> win_gt = gt;
        win_gt[0] = gt[0] + x0 * gt[1] + y0 * gt[2];
        win_gt[3] = gt[3] + x0 * gt[4] + y0 * gt[5];
        mask_ds->SetGeoTransform(win_gt.data());
        mask_ds->SetSpatialRef(ras_srs);
        mask_ds->GetRasterBand(1)->Fill(0.0);

        int band_list[1] = {1};
        double burn_val[1] = {1.0};
        OGRGeometryH geom_h = reinterpret_cast<OGRGeometryH>(geom);
        GDALRasterizeGeometries(mask_ds.get(), 1, band_list, 1, &geom_h,
                                nullptr, nullptr, burn_val, nullptr, nullptr, nullptr);

        const std::size_t wpix = static_cast<std::size_t>(ww) * static_cast<std::size_t>(hh);
        std::vector<std::uint8_t> m_buf(wpix);
        std::vector<float> v_buf(wpix);
        mask_ds->GetRasterBand(1)->RasterIO(GF_Read, 0, 0, ww, hh, m_buf.data(), ww, hh, GDT_Byte, 0, 0);
        band->RasterIO(GF_Read, x0, y0, ww, hh, v_buf.data(), ww, hh, GDT_Float32, 0, 0);

        std::int64_t cnt = 0;
        double sum = 0.0, sum2 = 0.0;
        double mn = std::numeric_limits<double>::max();
        double mx = std::numeric_limits<double>::lowest();
        for (std::size_t i = 0; i < wpix; ++i) {
            if (m_buf[i] == 0) continue;
            const float val = v_buf[i];
            if (std::isnan(val) || (has_nd != 0 && static_cast<double>(val) == nodata)) continue;
            const double d = static_cast<double>(val);
            sum += d;
            sum2 += d * d;
            mn = std::min(mn, d);
            mx = std::max(mx, d);
            cnt++;
        }

        if (cnt > 0) {
            const double mean = sum / static_cast<double>(cnt);
            const double var = std::max(0.0, (sum2 / static_cast<double>(cnt)) - mean * mean);
            feat->SetField(f_mean.c_str(), mean);
            feat->SetField(f_std.c_str(), std::sqrt(var));
            feat->SetField(f_min.c_str(), mn);
            feat->SetField(f_max.c_str(), mx);
            feat->SetField(f_cnt.c_str(), static_cast<GIntBig>(cnt));
            result.enriched_count++;
        }

        [[maybe_unused]] auto err = out_layer->SetFeature(feat.get());
    }

    if (in_tx) {
        out_ds->CommitTransaction();
    }
    out_ds.reset();

    if (auto ref_out = core::make_artifact_ref("output_vector", *vout)) {
        manifest.outputs.push_back(std::move(*ref_out));
    }
    const auto t_end = std::chrono::steady_clock::now();
    manifest.duration_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
    manifest.success = true;
    result.manifest = std::move(manifest);
    return result;
}

} // namespace gisk::ops
