#include "gisk/core/catalog.hpp"
#include "gisk/version.hpp"

namespace gisk::core {

nlohmann::json CapabilityEntry::to_json() const {
    return {
        {"id", id},
        {"version", version},
        {"name", name},
        {"description", description},
        {"development_status", development_status},
        {"validation", {
            {"computational", computational_validation},
            {"scientific", scientific_validation},
        }},
        {"input_schema", input_schema},
        {"output_schema", output_schema},
        {"parameters", parameters},
        {"requirements", requirements},
        {"operational_limits", operational_limits},
        {"known_limitations", known_limitations},
    };
}

const std::vector<CapabilityEntry>& CapabilityCatalog::all() {
    static const std::vector<CapabilityEntry> entries = {
        {
            .id = "gisk.inspect_raster",
            .version = std::string(kVersion),
            .name = "Inspect Raster",
            .description = "Read-only inspection of raster dimensions, bands, geotransform, SRS, NoData, and SHA-256 identity.",
            .development_status = "OPERATIONAL",
            .computational_validation = "VERIFIED_UNIT_AND_REAL_DATA",
            .scientific_validation = "NOT_APPLICABLE",
            .input_schema = {
                {"type", "object"},
                {"required", {"path"}},
                {"properties", {
                    {"path", {{"type", "string"}}},
                    {"compute_statistics", {{"type", "boolean"}, {"default", false}}},
                }},
            },
            .output_schema = {{"type", "object"}, {"description", "RasterMetadata JSON"}},
            .parameters = {{"compute_statistics", "boolean (optional)"}},
            .requirements = {"GDAL >= 3.8", "Read access within allowed_root"},
            .operational_limits = {"Read-only; never modifies input"},
            .known_limitations = {"Statistics computation scans all pixels when enabled"},
        },
        {
            .id = "gisk.inspect_vector",
            .version = std::string(kVersion),
            .name = "Inspect Vector",
            .description = "Read-only inspection of vector layers, geometry types, feature counts, SRS, extent, and SHA-256 identity.",
            .development_status = "OPERATIONAL",
            .computational_validation = "VERIFIED_UNIT_AND_REAL_DATA",
            .scientific_validation = "NOT_APPLICABLE",
            .input_schema = {
                {"type", "object"},
                {"required", {"path"}},
                {"properties", {{"path", {{"type", "string"}}}}},
            },
            .output_schema = {{"type", "object"}, {"description", "VectorMetadata JSON"}},
            .parameters = nlohmann::json::object(),
            .requirements = {"GDAL/OGR >= 3.8", "Read access within allowed_root"},
            .operational_limits = {"Read-only; never modifies input"},
            .known_limitations = {"Extent computation may scan features for drivers without cached extent"},
        },
        {
            .id = "gisk.classify_raster",
            .version = std::string(kVersion),
            .name = "Classify Raster (Experimental)",
            .description = "Generates a georeferenced thematic mask from RGB/multiband orthophotos using generalizable spectral/texture or k-means methods.",
            .development_status = "EXPERIMENTAL",
            .computational_validation = "VERIFIED_UNIT_AND_REAL_DATA",
            .scientific_validation = "UNVALIDATED_CANDIDATE_ONLY",
            .input_schema = {
                {"type", "object"},
                {"required", {"input_raster", "output_mask"}},
                {"properties", {
                    {"input_raster", {{"type", "string"}}},
                    {"output_mask", {{"type", "string"}}},
                    {"method", {{"type", "string"}, {"enum", {"arboreal_exg", "spectral_index", "unsupervised_kmeans", "supervised_knn"}}, {"default", "arboreal_exg"}}},
                    {"spectral_index", {{"type", "string"}, {"enum", {"exg", "ngrdi", "vari", "ndvi", "ndwi"}}, {"default", "exg"}}},
                    {"index_threshold", {{"type", "number"}, {"default", 0.08}}},
                    {"nir_band", {{"type", "integer"}, {"default", 0}}},
                    {"exg_threshold", {{"type", "number"}, {"default", 0.08}}},
                    {"ngrdi_threshold", {{"type", "number"}, {"default", 0.0}}},
                    {"morph_radius", {{"type", "integer"}, {"default", 1}}},
                    {"clusters", {{"type", "integer"}, {"default", 3}}},
                    {"seed", {{"type", "integer"}, {"default", 42}}},
                    {"knn_k", {{"type", "integer"}, {"default", 5}}},
                    {"use_glcm", {{"type", "boolean"}, {"default", false}}},
                    {"training_samples", {{"type", "array"}}},
                    {"model_in_path", {{"type", "string"}}},
                    {"model_out_path", {{"type", "string"}}},
                }},
            },
            .output_schema = {{"type", "object"}, {"description", "ClassifyResult + ExecutionManifest JSON"}},
            .parameters = {
                {"method", "arboreal_exg | spectral_index | unsupervised_kmeans | supervised_knn"},
                {"spectral_index", "exg | ngrdi | vari | ndvi | ndwi"},
                {"index_threshold", "Threshold for spectral_index"},
                {"nir_band", "1-based NIR band index for ndvi/ndwi (0 = none)"},
                {"exg_threshold", "Normalized Excess Green threshold"},
                {"ngrdi_threshold", "Normalized Green-Red Difference threshold"},
                {"morph_radius", "Morphological opening/closing radius in pixels (0..5)"},
                {"clusters", "Number of k-means clusters (2..16)"},
                {"seed", "Deterministic PRNG seed"},
                {"knn_k", "Number of nearest neighbors for supervised_knn (1..25)"},
                {"use_glcm", "Enable 2nd-order GLCM texture features for supervised_knn"},
            },
            .requirements = {"GDAL >= 3.8", "RGB (>=3 bands) raster with explicit CRS"},
            .operational_limits = {"Max 100,000,000 pixels by default", "Requires explicit CRS"},
            .known_limitations = {
                "Produces candidate thematic classes only; does not establish ecological identity (e.g. native forest).",
                "RGB-only indices are sensitive to illumination and shadow.",
            },
        },
        {
            .id = "gisk.polygonize",
            .version = std::string(kVersion),
            .name = "Polygonize Thematic Mask",
            .description = "Converts a thematic raster band into validated, georeferenced vector polygons with NoData exclusion and metric attributes.",
            .development_status = "OPERATIONAL",
            .computational_validation = "VERIFIED_UNIT_AND_REAL_DATA",
            .scientific_validation = "NOT_APPLICABLE",
            .input_schema = {
                {"type", "object"},
                {"required", {"input_raster", "output_vector"}},
                {"properties", {
                    {"input_raster", {{"type", "string"}}},
                    {"output_vector", {{"type", "string"}}},
                    {"band_index", {{"type", "integer"}, {"default", 1}}},
                    {"exclude_zero", {{"type", "boolean"}, {"default", true}}},
                    {"connectedness_8", {{"type", "boolean"}, {"default", false}}},
                    {"output_driver", {{"type", "string"}, {"default", "GPKG"}}},
                    {"reference_orthophoto", {{"type", "string"}}},
                    {"validate_and_fix", {{"type", "boolean"}, {"default", true}}},
                    {"compute_metrics", {{"type", "boolean"}, {"default", true}}},
                }},
            },
            .output_schema = {{"type", "object"}, {"description", "PolygonizeResult + ExecutionManifest JSON"}},
            .parameters = {
                {"band_index", "1-based band index"},
                {"exclude_zero", "Exclude background class 0"},
                {"connectedness_8", "Use 8-connectedness instead of 4"},
                {"output_driver", "GPKG | ESRI Shapefile | GeoJSON"},
                {"reference_orthophoto", "Optional orthophoto path for alignment verification"},
            },
            .requirements = {"GDAL >= 3.8 with GEOS", "Input raster with explicit CRS"},
            .operational_limits = {"Max 100,000,000 pixels by default", "Rejects missing CRS and alignment mismatch"},
            .known_limitations = {"Large highly-fragmented masks can produce many small polygons"},
        },
        {
            .id = "gisk.validate_geometry",
            .version = std::string(kVersion),
            .name = "Validate Vector Geometry",
            .description = "Validates all geometries in a vector layer using GEOS-backed IsValid() checks.",
            .development_status = "OPERATIONAL",
            .computational_validation = "VERIFIED_UNIT_AND_REAL_DATA",
            .scientific_validation = "NOT_APPLICABLE",
            .input_schema = {
                {"type", "object"},
                {"required", {"path"}},
                {"properties", {
                    {"path", {{"type", "string"}}},
                    {"layer_name", {{"type", "string"}}},
                }},
            },
            .output_schema = {{"type", "object"}, {"description", "GeometryValidationReport JSON"}},
            .parameters = {{"layer_name", "Optional layer name (defaults to first layer)"}},
            .requirements = {"GDAL/OGR with GEOS"},
            .operational_limits = {"Read-only"},
            .known_limitations = {},
        },
        {
            .id = "gisk.measure_vector",
            .version = std::string(kVersion),
            .name = "Measure Vector Layer",
            .description = "Computes total area (m2) and perimeter (m) using planar (projected) or geodesic (geographic) methods.",
            .development_status = "OPERATIONAL",
            .computational_validation = "VERIFIED_UNIT_AND_REAL_DATA",
            .scientific_validation = "NOT_APPLICABLE",
            .input_schema = {
                {"type", "object"},
                {"required", {"path"}},
                {"properties", {
                    {"path", {{"type", "string"}}},
                    {"layer_name", {{"type", "string"}}},
                }},
            },
            .output_schema = {{"type", "object"}, {"description", "LayerMeasurementSummary JSON"}},
            .parameters = {{"layer_name", "Optional layer name"}},
            .requirements = {"Explicit CRS on vector layer"},
            .operational_limits = {"Rejects layers without CRS"},
            .known_limitations = {},
        },
        {
            .id = "gisk.export_vector",
            .version = std::string(kVersion),
            .name = "Export Vector Format",
            .description = "Exports a vector layer between OGR formats (GPKG, ESRI Shapefile, GeoJSON) preserving SRS and provenance.",
            .development_status = "OPERATIONAL",
            .computational_validation = "VERIFIED_UNIT_AND_REAL_DATA",
            .scientific_validation = "NOT_APPLICABLE",
            .input_schema = {
                {"type", "object"},
                {"required", {"input_vector", "output_vector"}},
                {"properties", {
                    {"input_vector", {{"type", "string"}}},
                    {"output_vector", {{"type", "string"}}},
                    {"output_driver", {{"type", "string"}, {"default", "GPKG"}}},
                    {"layer_name", {{"type", "string"}}},
                }},
            },
            .output_schema = {{"type", "object"}, {"description", "ExecutionManifest JSON"}},
            .parameters = {{"output_driver", "GPKG | ESRI Shapefile | GeoJSON"}},
            .requirements = {"GDAL/OGR >= 3.8"},
            .operational_limits = {"ESRI Shapefile truncates field names > 10 chars"},
            .known_limitations = {"Shapefile format has 2GB limit and 10-char field name limit"},
        },
    };
    return entries;
}

std::optional<CapabilityEntry> CapabilityCatalog::find(const std::string& id) {
    for (const auto& entry : all()) {
        if (entry.id == id) {
            return entry;
        }
    }
    return std::nullopt;
}

nlohmann::json CapabilityCatalog::to_json() {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& entry : all()) {
        arr.push_back(entry.to_json());
    }
    return {
        {"constitution_id", kConstitutionId},
        {"gisk_version", kVersion},
        {"gdal_version", gdal_version()},
        {"capabilities", std::move(arr)},
    };
}

} // namespace gisk::core
