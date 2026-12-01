#include "gisk/core/catalog.hpp"
#include "gisk/version.hpp"

namespace gisk::core {

nlohmann::json CapabilityEntry::to_json() const {
    nlohmann::json j{
        {"id", id},
        {"version", version},
        {"name", name},
        {"description", description},
        {"usage_guidance", usage_guidance},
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
    if (!method_guidance.is_null() && !method_guidance.empty()) {
        j["method_guidance"] = method_guidance;
    }
    return j;
}

const std::vector<CapabilityEntry>& CapabilityCatalog::all() {
    static const std::vector<CapabilityEntry> entries = {
        {
            .id = "gisk.inspect_raster",
            .version = std::string(kVersion),
            .name = "Inspect Raster",
            .description = "Read-only inspection of raster dimensions, bands, geotransform, SRS, NoData, and SHA-256 identity.",
            .usage_guidance = "Use before processing any GeoTIFF to verify CRS, resolution, band count, and file integrity.",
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
            .usage_guidance = "Use to verify layer names, attribute schema, CRS, and feature counts of GeoPackage/Shapefile/GeoJSON files.",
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
            .usage_guidance = "Choose the method according to your sensor and goal: use 'arboreal_exg' for fast green-cover baseline in RGB, 'spectral_index' for NDVI/NDWI with NIR or VARI in RGB, 'unsupervised_kmeans' for exploratory stratification without samples, and 'supervised_knn' (with GLCM) to distinguish targets with similar color but different texture (e.g. canopy vs smooth pasture).",
            .method_guidance = {
                {"arboreal_exg", "Triagem rápida em ortofotos RGB: separa vegetação verde ativa de solo/estradas/água. Atenção: inclui pastagem verde vigorosa."},
                {"spectral_index", "Índices normalizados genéricos: use NDVI/NDWI quando houver banda NIR, ou VARI/ExG/NGRDI em RGB."},
                {"unsupervised_kmeans", "Descoberta exploratória sem amostras: agrupa a cena em k estratos espectrais-texturais."},
                {"supervised_knn", "Classificação supervisionada por amostras na cena (ou modelo salvo): use GLCM para diferenciar copa rugosa de pasto liso."},
            },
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
            .usage_guidance = "Use after classify_raster (or on any thematic GeoTIFF) to obtain validated GeoPackage polygons with area_m2 and perimeter_m. Set min_area_m2 (e.g. 25 or 100) to filter out tiny single-pixel noise.",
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
                    {"min_area_m2", {{"type", "number"}, {"default", 0.0}}},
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
            .usage_guidance = "Use to convert GeoPackage outputs into ESRI Shapefile or GeoJSON for external GIS tools.",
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
        {
            .id = "gisk.raster_diff",
            .version = std::string(kVersion),
            .name = "Raster Difference / Canopy Height Model (CHM)",
            .description = "Computes pixel-wise difference (raster_a - raster_b) with automatic grid alignment/resampling.",
            .usage_guidance = "Use with DSM as raster_a and DTM as raster_b (clamp_min=0.0) to generate a Canopy Height Model (CHM) in meters, separating tall tree formations from low pasture.",
            .development_status = "OPERATIONAL",
            .computational_validation = "VERIFIED_UNIT",
            .scientific_validation = "NOT_APPLICABLE",
            .input_schema = {
                {"type", "object"},
                {"required", {"raster_a", "raster_b"}},
                {"properties", {
                    {"raster_a", {{"type", "string"}}},
                    {"raster_b", {{"type", "string"}}},
                    {"output_raster", {{"type", "string"}}},
                    {"band_a", {{"type", "integer"}, {"default", 1}}},
                    {"band_b", {{"type", "integer"}, {"default", 1}}},
                    {"clamp_min", {{"type", "number"}, {"default", 0.0}}},
                }},
            },
            .output_schema = {{"type", "object"}, {"description", "RasterDiffResult + ExecutionManifest JSON"}},
            .parameters = {{"clamp_min", "Optional minimum value clamp (e.g. 0.0 for CHM)"}},
            .requirements = {"Compatible CRS on both rasters"},
            .operational_limits = {"Max 1,000,000,000 pixels by default"},
            .known_limitations = {"Accuracy depends on photogrammetric DSM/DTM quality"},
        },
        {
            .id = "gisk.zonal_stats",
            .version = std::string(kVersion),
            .name = "Zonal Statistics & Patch Morphometry",
            .description = "Enriches vector polygons with raster zonal stats (mean, stddev, min, max, pixels) and shape_index.",
            .usage_guidance = "Use on polygonized patches over a CHM (DSM - DTM) to measure canopy height mean and structural heterogeneity (stddev) plus shape_index, helping distinguish multi-strata native forest candidates from uniform plantations.",
            .development_status = "OPERATIONAL",
            .computational_validation = "VERIFIED_UNIT",
            .scientific_validation = "NOT_APPLICABLE",
            .input_schema = {
                {"type", "object"},
                {"required", {"input_vector", "value_raster"}},
                {"properties", {
                    {"input_vector", {{"type", "string"}}},
                    {"value_raster", {{"type", "string"}}},
                    {"output_vector", {{"type", "string"}}},
                    {"band_index", {{"type", "integer"}, {"default", 1}}},
                    {"field_prefix", {{"type", "string"}, {"default", "val"}}},
                    {"compute_shape_index", {{"type", "boolean"}, {"default", true}}},
                }},
            },
            .output_schema = {{"type", "object"}, {"description", "ZonalStatsResult + ExecutionManifest JSON"}},
            .parameters = {{"field_prefix", "Prefix for output attributes (e.g. chm -> chm_mean, chm_stddev)"}},
            .requirements = {"Compatible CRS between vector layer and value raster"},
            .operational_limits = {"Processes feature-by-feature using local rasterization"},
            .known_limitations = {"Sub-pixel polygons may have 0 rasterized pixels"},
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
