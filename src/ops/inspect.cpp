#include "gisk/ops/inspect.hpp"
#include "gisk/core/integrity.hpp"
#include "gisk/core/provenance.hpp"
#include "gisk/core/raii.hpp"

#include <cpl_string.h>
#include <gdal_priv.h>
#include <ogrsf_frmts.h>

#include <algorithm>
#include <array>
#include <format>

namespace gisk::ops {

namespace {

nlohmann::json srs_to_json(const core::SpatialReferenceInfo& srs) {
    nlohmann::json j;
    j["has_crs"] = srs.has_crs;
    if (!srs.has_crs) {
        return j;
    }
    j["name"] = srs.name;
    if (srs.authority) {
        j["authority"] = *srs.authority;
    }
    j["is_projected"] = srs.is_projected;
    j["is_geographic"] = srs.is_geographic;
    if (srs.is_projected) {
        j["linear_unit_name"] = srs.linear_unit_name;
        j["linear_unit_to_meters"] = srs.linear_unit_to_meters;
    }
    if (srs.is_geographic) {
        j["angular_unit_name"] = srs.angular_unit_name;
        j["angular_unit_to_radians"] = srs.angular_unit_to_radians;
    }
    j["axis_mapping_strategy"] = srs.axis_mapping_strategy;
    j["wkt2"] = srs.wkt2;
    return j;
}

BoundingBox extent_from_geotransform(const std::array<double, 6>& gt, int width, int height) {
    const auto transform_corner = [&](double px, double py) -> std::pair<double, double> {
        return {
            gt[0] + px * gt[1] + py * gt[2],
            gt[3] + px * gt[4] + py * gt[5],
        };
    };

    const auto c0 = transform_corner(0.0, 0.0);
    const auto c1 = transform_corner(static_cast<double>(width), 0.0);
    const auto c2 = transform_corner(0.0, static_cast<double>(height));
    const auto c3 = transform_corner(static_cast<double>(width), static_cast<double>(height));

    const auto [min_x, max_x] = std::minmax({c0.first, c1.first, c2.first, c3.first});
    const auto [min_y, max_y] = std::minmax({c0.second, c1.second, c2.second, c3.second});
    return BoundingBox{min_x, min_y, max_x, max_y};
}

} // namespace

nlohmann::json RasterMetadata::to_json() const {
    nlohmann::json j;
    j["path"] = path;
    j["sha256"] = sha256;
    j["size_bytes"] = size_bytes;
    j["driver_short_name"] = driver_short_name;
    j["driver_long_name"] = driver_long_name;
    j["width"] = width;
    j["height"] = height;
    j["band_count"] = band_count;
    j["has_geotransform"] = has_geotransform;
    if (has_geotransform) {
        j["geotransform"] = geotransform;
        j["extent"] = {
            {"min_x", extent.min_x},
            {"min_y", extent.min_y},
            {"max_x", extent.max_x},
            {"max_y", extent.max_y},
        };
        j["pixel_width"] = pixel_width;
        j["pixel_height"] = pixel_height;
    }
    j["srs"] = srs_to_json(srs);

    nlohmann::json bands_arr = nlohmann::json::array();
    for (const auto& b : bands) {
        nlohmann::json bj;
        bj["index"] = b.index;
        bj["data_type"] = b.data_type;
        if (b.nodata_value) {
            bj["nodata_value"] = *b.nodata_value;
        } else {
            bj["nodata_value"] = nullptr;
        }
        bj["color_interpretation"] = b.color_interpretation;
        bj["block_width"] = b.block_width;
        bj["block_height"] = b.block_height;
        if (b.min && b.max && b.mean && b.stddev) {
            bj["statistics"] = {
                {"min", *b.min},
                {"max", *b.max},
                {"mean", *b.mean},
                {"stddev", *b.stddev},
            };
        }
        bands_arr.push_back(std::move(bj));
    }
    j["bands"] = std::move(bands_arr);

    nlohmann::json md_obj = nlohmann::json::object();
    for (const auto& [k, v] : metadata) {
        md_obj[k] = v;
    }
    j["metadata"] = std::move(md_obj);
    return j;
}

nlohmann::json VectorMetadata::to_json() const {
    nlohmann::json j;
    j["path"] = path;
    j["sha256"] = sha256;
    j["size_bytes"] = size_bytes;
    j["driver_short_name"] = driver_short_name;
    j["driver_long_name"] = driver_long_name;

    nlohmann::json layers_arr = nlohmann::json::array();
    for (const auto& l : layers) {
        nlohmann::json lj;
        lj["name"] = l.name;
        lj["geometry_type"] = l.geometry_type;
        lj["feature_count"] = l.feature_count;
        lj["srs"] = srs_to_json(l.srs);
        lj["has_extent"] = l.has_extent;
        if (l.has_extent) {
            lj["extent"] = {
                {"min_x", l.extent.min_x},
                {"min_y", l.extent.min_y},
                {"max_x", l.extent.max_x},
                {"max_y", l.extent.max_y},
            };
        }
        nlohmann::json fields_arr = nlohmann::json::array();
        for (const auto& f : l.fields) {
            fields_arr.push_back({
                {"name", f.name},
                {"type_name", f.type_name},
                {"width", f.width},
                {"precision", f.precision},
                {"nullable", f.nullable},
            });
        }
        lj["fields"] = std::move(fields_arr);
        layers_arr.push_back(std::move(lj));
    }
    j["layers"] = std::move(layers_arr);
    return j;
}

Result<RasterMetadata> inspect_raster(
    const std::filesystem::path& path,
    const InspectOptions& options) {
    core::ensure_gdal_registered();

    auto valid_path = core::validate_input_path(path, options.allowed_root);
    if (!valid_path) {
        return std::unexpected(valid_path.error());
    }

    auto artifact = core::make_artifact_ref("input_raster", *valid_path);
    if (!artifact) {
        return std::unexpected(artifact.error());
    }

    core::UniqueDataset ds(static_cast<GDALDataset*>(
        GDALOpenEx(valid_path->c_str(), GDAL_OF_RASTER | GDAL_OF_READONLY,
                   nullptr, nullptr, nullptr)));
    if (!ds) {
        return make_error(ErrorCode::UnsupportedFormat,
                          std::format("Failed to open raster dataset: {}", valid_path->string()));
    }

    RasterMetadata meta;
    meta.path = artifact->path;
    meta.sha256 = artifact->sha256;
    meta.size_bytes = artifact->size_bytes;

    if (GDALDriver* drv = ds->GetDriver(); drv != nullptr) {
        if (const char* s = drv->GetDescription(); s != nullptr) {
            meta.driver_short_name = s;
        }
        if (const char* l = drv->GetMetadataItem(GDAL_DMD_LONGNAME); l != nullptr) {
            meta.driver_long_name = l;
        }
    }

    meta.width = ds->GetRasterXSize();
    meta.height = ds->GetRasterYSize();
    meta.band_count = ds->GetRasterCount();

    if (ds->GetGeoTransform(meta.geotransform.data()) == CE_None) {
        meta.has_geotransform = true;
        meta.extent = extent_from_geotransform(meta.geotransform, meta.width, meta.height);
        meta.pixel_width = std::abs(meta.geotransform[1]);
        meta.pixel_height = std::abs(meta.geotransform[5]);
    }

    meta.srs = core::extract_spatial_ref(ds->GetSpatialRef());

    if (char** md = ds->GetMetadata(nullptr); md != nullptr) {
        for (int i = 0; md[i] != nullptr; ++i) {
            const std::string_view entry(md[i]);
            if (const auto pos = entry.find('='); pos != std::string_view::npos) {
                meta.metadata.emplace(std::string(entry.substr(0, pos)),
                                      std::string(entry.substr(pos + 1)));
            }
        }
    }

    meta.bands.reserve(static_cast<std::size_t>(meta.band_count));
    for (int i = 1; i <= meta.band_count; ++i) {
        GDALRasterBand* band = ds->GetRasterBand(i);
        if (band == nullptr) {
            continue;
        }

        BandMetadata bm;
        bm.index = i;
        bm.data_type = GDALGetDataTypeName(band->GetRasterDataType());
        bm.color_interpretation = GDALGetColorInterpretationName(band->GetColorInterpretation());
        band->GetBlockSize(&bm.block_width, &bm.block_height);

        int has_nodata = 0;
        const double nd = band->GetNoDataValue(&has_nodata);
        if (has_nodata != 0) {
            bm.nodata_value = nd;
        }

        if (options.compute_statistics) {
            double mn = 0.0, mx = 0.0, mean = 0.0, sd = 0.0;
            if (band->ComputeStatistics(FALSE, &mn, &mx, &mean, &sd, nullptr, nullptr) == CE_None) {
                bm.min = mn;
                bm.max = mx;
                bm.mean = mean;
                bm.stddev = sd;
            }
        }
        meta.bands.push_back(std::move(bm));
    }

    return meta;
}

Result<VectorMetadata> inspect_vector(
    const std::filesystem::path& path,
    const InspectOptions& options) {
    core::ensure_gdal_registered();

    auto valid_path = core::validate_input_path(path, options.allowed_root);
    if (!valid_path) {
        return std::unexpected(valid_path.error());
    }

    auto artifact = core::make_artifact_ref("input_vector", *valid_path);
    if (!artifact) {
        return std::unexpected(artifact.error());
    }

    core::UniqueDataset ds(static_cast<GDALDataset*>(
        GDALOpenEx(valid_path->c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY,
                   nullptr, nullptr, nullptr)));
    if (!ds) {
        return make_error(ErrorCode::UnsupportedFormat,
                          std::format("Failed to open vector dataset: {}", valid_path->string()));
    }

    VectorMetadata meta;
    meta.path = artifact->path;
    meta.sha256 = artifact->sha256;
    meta.size_bytes = artifact->size_bytes;

    if (GDALDriver* drv = ds->GetDriver(); drv != nullptr) {
        if (const char* s = drv->GetDescription(); s != nullptr) {
            meta.driver_short_name = s;
        }
        if (const char* l = drv->GetMetadataItem(GDAL_DMD_LONGNAME); l != nullptr) {
            meta.driver_long_name = l;
        }
    }

    const int layer_count = ds->GetLayerCount();
    meta.layers.reserve(static_cast<std::size_t>(layer_count));

    for (int i = 0; i < layer_count; ++i) {
        OGRLayer* layer = ds->GetLayer(i);
        if (layer == nullptr) {
            continue;
        }

        VectorLayerMetadata lm;
        if (const char* name = layer->GetName(); name != nullptr) {
            lm.name = name;
        }
        lm.geometry_type = OGRGeometryTypeToName(layer->GetGeomType());
        lm.feature_count = layer->GetFeatureCount();
        lm.srs = core::extract_spatial_ref(layer->GetSpatialRef());

        OGREnvelope env;
        if (layer->GetExtent(&env, TRUE) == OGRERR_NONE) {
            lm.has_extent = true;
            lm.extent = BoundingBox{env.MinX, env.MinY, env.MaxX, env.MaxY};
        }

        if (const OGRFeatureDefn* defn = layer->GetLayerDefn(); defn != nullptr) {
            const int field_count = defn->GetFieldCount();
            lm.fields.reserve(static_cast<std::size_t>(field_count));
            for (int f = 0; f < field_count; ++f) {
                const OGRFieldDefn* fdef = defn->GetFieldDefn(f);
                if (fdef == nullptr) {
                    continue;
                }
                lm.fields.push_back(FieldSchema{
                    .name = fdef->GetNameRef() ? fdef->GetNameRef() : "",
                    .type_name = OGRFieldDefn::GetFieldTypeName(fdef->GetType()),
                    .width = fdef->GetWidth(),
                    .precision = fdef->GetPrecision(),
                    .nullable = fdef->IsNullable() != 0,
                });
            }
        }

        meta.layers.push_back(std::move(lm));
    }

    return meta;
}

} // namespace gisk::ops
