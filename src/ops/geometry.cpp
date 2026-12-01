#include "gisk/ops/geometry.hpp"
#include "gisk/core/integrity.hpp"
#include "gisk/core/raii.hpp"

#include <ogr_api.h>
#include <ogrsf_frmts.h>

#include <format>

namespace gisk::ops {

namespace {

OGRLayer* select_layer(GDALDataset* ds, const std::string& layer_name) {
    if (layer_name.empty()) {
        return ds->GetLayer(0);
    }
    return ds->GetLayerByName(layer_name.c_str());
}

bool is_areal_geometry(const OGRGeometry& geom) {
    const auto flat_type = wkbFlatten(geom.getGeometryType());
    return flat_type == wkbPolygon || flat_type == wkbMultiPolygon ||
           flat_type == wkbCurvePolygon || flat_type == wkbMultiSurface;
}

} // namespace

nlohmann::json GeometryValidationReport::to_json() const {
    nlohmann::json j;
    j["path"] = path;
    j["layer_name"] = layer_name;
    j["total_features"] = total_features;
    j["valid_features"] = valid_features;
    j["invalid_features"] = invalid_features;
    j["null_geometries"] = null_geometries;
    j["all_valid"] = all_valid();

    nlohmann::json issues_arr = nlohmann::json::array();
    for (const auto& issue : issues) {
        issues_arr.push_back({
            {"fid", issue.fid},
            {"reason", issue.reason},
        });
    }
    j["issues"] = std::move(issues_arr);
    return j;
}

nlohmann::json LayerMeasurementSummary::to_json() const {
    return {
        {"path", path},
        {"layer_name", layer_name},
        {"feature_count", feature_count},
        {"total_area_m2", total_area_m2},
        {"total_perimeter_m", total_perimeter_m},
        {"method", method},
    };
}

Result<MeasurementResult> calculate_area(
    const OGRGeometry& geometry,
    const OGRSpatialReference* srs) {
    if (srs == nullptr || srs->IsEmpty()) {
        return make_error(ErrorCode::MissingSpatialReference,
                          "Cannot calculate area without an explicit spatial reference system");
    }

    if (srs->IsProjected()) {
        const double linear_to_m = srs->GetLinearUnits(nullptr);
        const double raw_area = OGR_G_Area(
            reinterpret_cast<OGRGeometryH>(const_cast<OGRGeometry*>(&geometry)));
        return MeasurementResult{
            .value = raw_area * linear_to_m * linear_to_m,
            .unit = "m2",
            .method = "planar_projected",
        };
    }

    if (srs->IsGeographic()) {
        core::UniqueGeometry cloned;
        const OGRGeometry* geom_with_srs = &geometry;
        if (geometry.getSpatialReference() == nullptr) {
            cloned.reset(geometry.clone());
            cloned->assignSpatialReference(srs);
            geom_with_srs = cloned.get();
        }
        const double area_m2 = OGR_G_GeodesicArea(
            reinterpret_cast<OGRGeometryH>(const_cast<OGRGeometry*>(geom_with_srs)));
        if (area_m2 < 0.0) {
            return make_error(ErrorCode::GdalError,
                              "Geodesic area calculation failed");
        }
        return MeasurementResult{
            .value = area_m2,
            .unit = "m2",
            .method = "geodesic_ellipsoidal",
        };
    }

    return make_error(ErrorCode::UnsupportedFormat,
                      "Spatial reference is neither projected nor geographic");
}

Result<MeasurementResult> calculate_perimeter(
    const OGRGeometry& geometry,
    const OGRSpatialReference* srs) {
    if (srs == nullptr || srs->IsEmpty()) {
        return make_error(ErrorCode::MissingSpatialReference,
                          "Cannot calculate perimeter without an explicit spatial reference system");
    }

    core::UniqueGeometry boundary_guard;
    const OGRGeometry* target = &geometry;
    if (is_areal_geometry(geometry)) {
        boundary_guard.reset(geometry.Boundary());
        if (!boundary_guard) {
            return make_error(ErrorCode::InvalidGeometry,
                              "Failed to extract polygon boundary for perimeter calculation");
        }
        target = boundary_guard.get();
    }

    if (srs->IsProjected()) {
        const double linear_to_m = srs->GetLinearUnits(nullptr);
        const double raw_len = OGR_G_Length(
            reinterpret_cast<OGRGeometryH>(const_cast<OGRGeometry*>(target)));
        return MeasurementResult{
            .value = raw_len * linear_to_m,
            .unit = "m",
            .method = "planar_projected",
        };
    }

    if (srs->IsGeographic()) {
        core::UniqueGeometry cloned;
        const OGRGeometry* geom_with_srs = target;
        if (target->getSpatialReference() == nullptr) {
            cloned.reset(target->clone());
            cloned->assignSpatialReference(srs);
            geom_with_srs = cloned.get();
        }
        const double len_m = OGR_G_GeodesicLength(
            reinterpret_cast<OGRGeometryH>(const_cast<OGRGeometry*>(geom_with_srs)));
        if (len_m < 0.0) {
            return make_error(ErrorCode::GdalError,
                              "Geodesic perimeter calculation failed");
        }
        return MeasurementResult{
            .value = len_m,
            .unit = "m",
            .method = "geodesic_ellipsoidal",
        };
    }

    return make_error(ErrorCode::UnsupportedFormat,
                      "Spatial reference is neither projected nor geographic");
}

Result<GeometryValidationReport> validate_geometry(
    const std::filesystem::path& vector_path,
    const std::string& layer_name,
    const std::optional<std::filesystem::path>& allowed_root) {
    core::ensure_gdal_registered();

    auto valid_path = core::validate_input_path(vector_path, allowed_root);
    if (!valid_path) {
        return std::unexpected(valid_path.error());
    }

    core::UniqueDataset ds(static_cast<GDALDataset*>(
        GDALOpenEx(valid_path->c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY,
                   nullptr, nullptr, nullptr)));
    if (!ds) {
        return make_error(ErrorCode::UnsupportedFormat,
                          std::format("Failed to open vector dataset: {}", valid_path->string()));
    }

    OGRLayer* layer = select_layer(ds.get(), layer_name);
    if (layer == nullptr) {
        return make_error(ErrorCode::InvalidArgument,
                          std::format("Layer '{}' not found in dataset", layer_name));
    }

    GeometryValidationReport report;
    report.path = valid_path->string();
    report.layer_name = layer->GetName() ? layer->GetName() : "";

    layer->ResetReading();
    while (true) {
        core::UniqueFeature feat(layer->GetNextFeature());
        if (!feat) {
            break;
        }
        report.total_features++;

        const OGRGeometry* geom = feat->GetGeometryRef();
        if (geom == nullptr) {
            report.null_geometries++;
            report.issues.push_back(GeometryValidationIssue{
                .fid = feat->GetFID(),
                .reason = "Null geometry",
            });
            continue;
        }

        if (geom->IsValid()) {
            report.valid_features++;
        } else {
            report.invalid_features++;
            report.issues.push_back(GeometryValidationIssue{
                .fid = feat->GetFID(),
                .reason = "Geometry failed GEOS IsValid() check",
            });
        }
    }

    return report;
}

Result<LayerMeasurementSummary> measure_vector_layer(
    const std::filesystem::path& vector_path,
    const std::string& layer_name,
    const std::optional<std::filesystem::path>& allowed_root) {
    core::ensure_gdal_registered();

    auto valid_path = core::validate_input_path(vector_path, allowed_root);
    if (!valid_path) {
        return std::unexpected(valid_path.error());
    }

    core::UniqueDataset ds(static_cast<GDALDataset*>(
        GDALOpenEx(valid_path->c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY,
                   nullptr, nullptr, nullptr)));
    if (!ds) {
        return make_error(ErrorCode::UnsupportedFormat,
                          std::format("Failed to open vector dataset: {}", valid_path->string()));
    }

    OGRLayer* layer = select_layer(ds.get(), layer_name);
    if (layer == nullptr) {
        return make_error(ErrorCode::InvalidArgument,
                          std::format("Layer '{}' not found in dataset", layer_name));
    }

    const OGRSpatialReference* srs = layer->GetSpatialRef();
    if (srs == nullptr || srs->IsEmpty()) {
        return make_error(ErrorCode::MissingSpatialReference,
                          "Vector layer has no spatial reference system; cannot measure");
    }

    LayerMeasurementSummary summary;
    summary.path = valid_path->string();
    summary.layer_name = layer->GetName() ? layer->GetName() : "";

    layer->ResetReading();
    while (true) {
        core::UniqueFeature feat(layer->GetNextFeature());
        if (!feat) {
            break;
        }
        const OGRGeometry* geom = feat->GetGeometryRef();
        if (geom == nullptr) {
            continue;
        }

        auto area = calculate_area(*geom, srs);
        if (!area) {
            return std::unexpected(area.error());
        }
        auto perim = calculate_perimeter(*geom, srs);
        if (!perim) {
            return std::unexpected(perim.error());
        }

        summary.feature_count++;
        summary.total_area_m2 += area->value;
        summary.total_perimeter_m += perim->value;
        summary.method = area->method;
    }

    return summary;
}

} // namespace gisk::ops
