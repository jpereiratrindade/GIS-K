#include "gisk/ops/polygonize.hpp"
#include "gisk/core/integrity.hpp"
#include "gisk/core/provenance.hpp"
#include "gisk/core/raii.hpp"
#include "gisk/ops/geometry.hpp"
#include "gisk/version.hpp"

#include <cpl_conv.h>
#include <gdal_alg.h>
#include <gdal_priv.h>
#include <ogrsf_frmts.h>

#include <chrono>
#include <cmath>
#include <format>

namespace gisk::ops {

namespace {

bool geotransforms_match(const std::array<double, 6>& a,
                         const std::array<double, 6>& b,
                         double eps = 1e-6) {
    for (std::size_t i = 0; i < 6; ++i) {
        if (std::abs(a[i] - b[i]) > eps) {
            return false;
        }
    }
    return true;
}

Result<void> verify_orthophoto_alignment(
    GDALDataset* mask_ds,
    const OGRSpatialReference* mask_srs,
    const std::filesystem::path& ortho_path,
    const std::optional<std::filesystem::path>& allowed_root,
    core::ExecutionManifest& manifest) {
    auto valid_ortho = core::validate_input_path(ortho_path, allowed_root);
    if (!valid_ortho) {
        return std::unexpected(valid_ortho.error());
    }

    auto ortho_ref = core::make_artifact_ref("reference_orthophoto", *valid_ortho);
    if (!ortho_ref) {
        return std::unexpected(ortho_ref.error());
    }
    manifest.inputs.push_back(std::move(*ortho_ref));

    core::UniqueDataset ortho_ds(static_cast<GDALDataset*>(
        GDALOpenEx(valid_ortho->c_str(), GDAL_OF_RASTER | GDAL_OF_READONLY,
                   nullptr, nullptr, nullptr)));
    if (!ortho_ds) {
        return make_error(ErrorCode::UnsupportedFormat,
                          std::format("Failed to open reference orthophoto: {}", valid_ortho->string()));
    }

    if (ortho_ds->GetRasterXSize() != mask_ds->GetRasterXSize() ||
        ortho_ds->GetRasterYSize() != mask_ds->GetRasterYSize()) {
        return make_error(ErrorCode::AlignmentMismatch,
                          std::format("Dimension mismatch: mask is {}x{}, orthophoto is {}x{}",
                                      mask_ds->GetRasterXSize(), mask_ds->GetRasterYSize(),
                                      ortho_ds->GetRasterXSize(), ortho_ds->GetRasterYSize()));
    }

    std::array<double, 6> mask_gt{};
    std::array<double, 6> ortho_gt{};
    if (mask_ds->GetGeoTransform(mask_gt.data()) != CE_None ||
        ortho_ds->GetGeoTransform(ortho_gt.data()) != CE_None) {
        return make_error(ErrorCode::AlignmentMismatch,
                          "Both mask and reference orthophoto must have geotransforms");
    }

    if (!geotransforms_match(mask_gt, ortho_gt)) {
        return make_error(ErrorCode::AlignmentMismatch,
                          "GeoTransform mismatch between mask and reference orthophoto");
    }

    if (!core::are_spatial_refs_compatible(mask_srs, ortho_ds->GetSpatialRef())) {
        return make_error(ErrorCode::AlignmentMismatch,
                          "Spatial reference mismatch between mask and reference orthophoto");
    }

    return {};
}

} // namespace

nlohmann::json PolygonizeResult::to_json() const {
    return {
        {"output_path", output_path},
        {"polygon_count", polygon_count},
        {"valid_geometry_count", valid_geometry_count},
        {"repaired_geometry_count", repaired_geometry_count},
        {"total_area_m2", total_area_m2},
        {"total_perimeter_m", total_perimeter_m},
        {"measurement_method", measurement_method},
        {"srs_authority", srs.authority.value_or("")},
        {"manifest", manifest.to_json()},
    };
}

Result<PolygonizeResult> polygonize(
    const std::filesystem::path& input_raster,
    const std::filesystem::path& output_vector,
    const PolygonizeOptions& options) {
    core::ensure_gdal_registered();
    const auto t_start = std::chrono::steady_clock::now();

    core::ExecutionManifest manifest;
    manifest.operation = "polygonize";
    manifest.gisk_version = std::string(kVersion);
    manifest.gdal_version = std::string(gdal_version());
    manifest.timestamp_utc = core::current_utc_iso8601();
    manifest.parameters.emplace("band_index", std::to_string(options.band_index));
    manifest.parameters.emplace("connectedness", options.connectedness_8 ? "8" : "4");
    manifest.parameters.emplace("use_mask_band", options.use_mask_band ? "true" : "false");
    manifest.parameters.emplace("exclude_zero", options.exclude_zero ? "true" : "false");
    manifest.parameters.emplace("output_driver", options.output_driver);
    manifest.parameters.emplace("validate_and_fix", options.validate_and_fix ? "true" : "false");
    manifest.parameters.emplace("compute_metrics", options.compute_metrics ? "true" : "false");
    if (options.explicit_nodata) {
        manifest.parameters.emplace("explicit_nodata", std::format("{}", *options.explicit_nodata));
    }

    auto valid_in = core::validate_input_path(input_raster, options.allowed_root);
    if (!valid_in) {
        return std::unexpected(valid_in.error());
    }
    auto valid_out = core::validate_output_path(output_vector, options.allowed_root);
    if (!valid_out) {
        return std::unexpected(valid_out.error());
    }

    auto in_ref = core::make_artifact_ref("input_raster", *valid_in);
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

    const auto total_pixels = static_cast<std::uint64_t>(in_ds->GetRasterXSize()) *
                              static_cast<std::uint64_t>(in_ds->GetRasterYSize());
    if (total_pixels > options.max_pixels) {
        return make_error(ErrorCode::ResourceLimitExceeded,
                          std::format("Raster pixel count ({}) exceeds limit ({})",
                                      total_pixels, options.max_pixels));
    }

    if (options.band_index < 1 || options.band_index > in_ds->GetRasterCount()) {
        return make_error(ErrorCode::InvalidArgument,
                          std::format("Band index {} out of range [1..{}]",
                                      options.band_index, in_ds->GetRasterCount()));
    }

    const OGRSpatialReference* src_srs = in_ds->GetSpatialRef();
    const auto srs_info = core::extract_spatial_ref(src_srs);
    if (!srs_info.has_crs) {
        return make_error(ErrorCode::MissingSpatialReference,
                          "Input raster has no spatial reference system; cannot polygonize");
    }

    if (options.reference_orthophoto) {
        auto align_res = verify_orthophoto_alignment(
            in_ds.get(), src_srs, *options.reference_orthophoto, options.allowed_root, manifest);
        if (!align_res) {
            return std::unexpected(align_res.error());
        }
    }

    GDALRasterBand* band = in_ds->GetRasterBand(options.band_index);
    if (band == nullptr) {
        return make_error(ErrorCode::GdalError, "Failed to retrieve raster band");
    }

    int has_band_nodata = 0;
    const double band_nodata = band->GetNoDataValue(&has_band_nodata);

    // Stage 1: Polygonize into an in-memory OGR layer so we can filter, validate, and measure cleanly.
    GDALDriver* mem_drv = GetGDALDriverManager()->GetDriverByName("Memory");
    if (mem_drv == nullptr) {
        return make_error(ErrorCode::InternalError, "GDAL Memory driver unavailable");
    }
    core::UniqueDataset mem_ds(mem_drv->Create("", 0, 0, 0, GDT_Unknown, nullptr));
    if (!mem_ds) {
        return make_error(ErrorCode::InternalError, "Failed to create in-memory vector dataset");
    }

    OGRLayer* mem_layer = mem_ds->CreateLayer(
        "temp_poly", const_cast<OGRSpatialReference*>(src_srs), wkbPolygon, nullptr);
    if (mem_layer == nullptr) {
        return make_error(ErrorCode::InternalError, "Failed to create in-memory polygon layer");
    }

    OGRFieldDefn class_field(options.class_field_name.c_str(), OFTInteger64);
    if (mem_layer->CreateField(&class_field) != OGRERR_NONE) {
        return make_error(ErrorCode::InternalError, "Failed to create class_id field");
    }

    GDALRasterBand* mask_band = options.use_mask_band ? band->GetMaskBand() : nullptr;
    char* poly_opts[] = {
        const_cast<char*>(options.connectedness_8 ? "8CONNECTED=8" : "8CONNECTED=4"),
        nullptr
    };

    if (GDALPolygonize(band, mask_band, mem_layer, 0, poly_opts, nullptr, nullptr) != CE_None) {
        return make_error(ErrorCode::GdalError, "GDALPolygonize failed");
    }

    // Stage 2: Create output dataset and copy filtered, validated, measured features.
    GDALDriver* out_drv = GetGDALDriverManager()->GetDriverByName(options.output_driver.c_str());
    if (out_drv == nullptr) {
        return make_error(ErrorCode::UnsupportedFormat,
                          std::format("Output vector driver '{}' not found", options.output_driver));
    }

    if (std::filesystem::exists(*valid_out)) {
        out_drv->Delete(valid_out->c_str());
    }
    if (valid_out->has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(valid_out->parent_path(), ec);
    }

    core::UniqueDataset out_ds(out_drv->Create(valid_out->c_str(), 0, 0, 0, GDT_Unknown, nullptr));
    if (!out_ds) {
        return make_error(ErrorCode::IoError,
                          std::format("Failed to create output vector dataset: {}", valid_out->string()));
    }

    OGRLayer* out_layer = out_ds->CreateLayer(
        options.layer_name.c_str(), const_cast<OGRSpatialReference*>(src_srs), wkbMultiPolygon, nullptr);
    if (out_layer == nullptr) {
        return make_error(ErrorCode::GdalError, "Failed to create output vector layer");
    }

    OGRFieldDefn out_class_field(options.class_field_name.c_str(), OFTInteger64);
    if (out_layer->CreateField(&out_class_field) != OGRERR_NONE) {
        return make_error(ErrorCode::GdalError, "Failed to create output class field");
    }

    const bool has_labels = !options.class_labels.empty();
    if (has_labels) {
        OGRFieldDefn label_field("class_label", OFTString);
        label_field.SetWidth(128);
        if (out_layer->CreateField(&label_field) != OGRERR_NONE) {
            return make_error(ErrorCode::GdalError, "Failed to create output class_label field");
        }
    }

    if (options.compute_metrics) {
        OGRFieldDefn area_field("area_m2", OFTReal);
        OGRFieldDefn perim_field("perimeter_m", OFTReal);
        if (out_layer->CreateField(&area_field) != OGRERR_NONE ||
            out_layer->CreateField(&perim_field) != OGRERR_NONE) {
            return make_error(ErrorCode::GdalError, "Failed to create metric fields");
        }
    }

    PolygonizeResult result;
    result.output_path = valid_out->string();
    result.srs = srs_info;

    const bool in_tx = (out_ds->StartTransaction() == OGRERR_NONE);

    mem_layer->ResetReading();
    while (true) {
        core::UniqueFeature src_feat(mem_layer->GetNextFeature());
        if (!src_feat) {
            break;
        }

        const std::int64_t class_val = src_feat->GetFieldAsInteger64(0);
        if (options.exclude_zero && class_val == 0) {
            continue;
        }
        if (options.explicit_nodata &&
            static_cast<double>(class_val) == *options.explicit_nodata) {
            continue;
        }
        if (has_band_nodata != 0 && static_cast<double>(class_val) == band_nodata) {
            continue;
        }

        const OGRGeometry* raw_geom = src_feat->GetGeometryRef();
        if (raw_geom == nullptr || raw_geom->IsEmpty()) {
            continue;
        }

        core::UniqueGeometry geom(raw_geom->clone());
        if (options.validate_and_fix && !geom->IsValid()) {
            core::UniqueGeometry fixed(geom->MakeValid());
            if (!fixed || !fixed->IsValid()) {
                manifest.warnings.push_back(
                    std::format("Skipped unrepairable invalid geometry for class {}", class_val));
                continue;
            }
            geom = std::move(fixed);
            result.repaired_geometry_count++;
        }

        if (geom->IsValid()) {
            result.valid_geometry_count++;
        }

        // Ensure MultiPolygon compatibility for layer
        if (wkbFlatten(geom->getGeometryType()) == wkbPolygon) {
            core::UniqueGeometry mp(OGRGeometryFactory::forceToMultiPolygon(geom.release()));
            geom = std::move(mp);
        }

        core::UniqueFeature out_feat(OGRFeature::CreateFeature(out_layer->GetLayerDefn()));
        out_feat->SetField(options.class_field_name.c_str(), static_cast<GIntBig>(class_val));

        if (has_labels) {
            if (auto it = options.class_labels.find(class_val); it != options.class_labels.end()) {
                out_feat->SetField("class_label", it->second.c_str());
            } else {
                out_feat->SetField("class_label", "unlabeled_candidate");
            }
        }

        if (options.compute_metrics || options.min_area_m2 > 0.0) {
            auto area = calculate_area(*geom, src_srs);
            if (!area) {
                return std::unexpected(area.error());
            }
            if (options.min_area_m2 > 0.0 && area->value < options.min_area_m2) {
                continue;
            }
            if (options.compute_metrics) {
                auto perim = calculate_perimeter(*geom, src_srs);
                if (!perim) {
                    return std::unexpected(perim.error());
                }
                out_feat->SetField("area_m2", area->value);
                out_feat->SetField("perimeter_m", perim->value);
                result.total_area_m2 += area->value;
                result.total_perimeter_m += perim->value;
                result.measurement_method = area->method;
            }
        }

        out_feat->SetGeometry(geom.get());
        if (out_layer->CreateFeature(out_feat.get()) != OGRERR_NONE) {
            if (in_tx) {
                out_ds->RollbackTransaction();
            }
            return make_error(ErrorCode::GdalError, "Failed to write polygon feature to output");
        }
        result.polygon_count++;
    }

    if (in_tx) {
        out_ds->CommitTransaction();
    }

    // Flush and close output dataset before hashing
    out_ds.reset();

    auto out_ref = core::make_artifact_ref("output_vector", *valid_out);
    if (!out_ref) {
        return std::unexpected(out_ref.error());
    }
    manifest.outputs.push_back(std::move(*out_ref));

    manifest.epistemic_notes.push_back(
        "Classification labels remain candidate designations; GIS-K does not assert "
        "ecological or scientific validity of derived geometries (GIS-K-CONST-001 §9.5).");

    const auto t_end = std::chrono::steady_clock::now();
    manifest.duration_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
    manifest.success = true;
    result.manifest = std::move(manifest);

    return result;
}

Result<core::ExecutionManifest> export_vector(
    const std::filesystem::path& input_vector,
    const std::filesystem::path& output_vector,
    const ExportVectorOptions& options) {
    core::ensure_gdal_registered();
    const auto t_start = std::chrono::steady_clock::now();

    core::ExecutionManifest manifest;
    manifest.operation = "export_vector";
    manifest.gisk_version = std::string(kVersion);
    manifest.gdal_version = std::string(gdal_version());
    manifest.timestamp_utc = core::current_utc_iso8601();
    manifest.parameters.emplace("output_driver", options.output_driver);
    if (!options.layer_name.empty()) {
        manifest.parameters.emplace("layer_name", options.layer_name);
    }

    auto valid_in = core::validate_input_path(input_vector, options.allowed_root);
    if (!valid_in) {
        return std::unexpected(valid_in.error());
    }
    auto valid_out = core::validate_output_path(output_vector, options.allowed_root);
    if (!valid_out) {
        return std::unexpected(valid_out.error());
    }

    auto in_ref = core::make_artifact_ref("input_vector", *valid_in);
    if (!in_ref) {
        return std::unexpected(in_ref.error());
    }
    manifest.inputs.push_back(std::move(*in_ref));

    core::UniqueDataset in_ds(static_cast<GDALDataset*>(
        GDALOpenEx(valid_in->c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY,
                   nullptr, nullptr, nullptr)));
    if (!in_ds) {
        return make_error(ErrorCode::UnsupportedFormat,
                          std::format("Failed to open input vector: {}", valid_in->string()));
    }

    OGRLayer* src_layer = options.layer_name.empty()
        ? in_ds->GetLayer(0)
        : in_ds->GetLayerByName(options.layer_name.c_str());
    if (src_layer == nullptr) {
        return make_error(ErrorCode::InvalidArgument, "Source vector layer not found");
    }

    GDALDriver* out_drv = GetGDALDriverManager()->GetDriverByName(options.output_driver.c_str());
    if (out_drv == nullptr) {
        return make_error(ErrorCode::UnsupportedFormat,
                          std::format("Output vector driver '{}' not found", options.output_driver));
    }

    if (std::filesystem::exists(*valid_out)) {
        out_drv->Delete(valid_out->c_str());
    }
    if (valid_out->has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(valid_out->parent_path(), ec);
    }

    core::UniqueDataset out_ds(out_drv->Create(valid_out->c_str(), 0, 0, 0, GDT_Unknown, nullptr));
    if (!out_ds) {
        return make_error(ErrorCode::IoError,
                          std::format("Failed to create output vector dataset: {}", valid_out->string()));
    }

    const char* target_layer_name = options.layer_name.empty()
        ? src_layer->GetName()
        : options.layer_name.c_str();
    if (out_ds->CopyLayer(src_layer, target_layer_name, nullptr) == nullptr) {
        return make_error(ErrorCode::GdalError, "Failed to export vector layer");
    }

    out_ds.reset();

    auto out_ref = core::make_artifact_ref("output_vector", *valid_out);
    if (!out_ref) {
        return std::unexpected(out_ref.error());
    }
    manifest.outputs.push_back(std::move(*out_ref));

    const auto t_end = std::chrono::steady_clock::now();
    manifest.duration_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
    manifest.success = true;
    return manifest;
}

} // namespace gisk::ops
