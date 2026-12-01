#pragma once

#include "gisk/core/error.hpp"

#include <ogr_spatialref.h>

#include <optional>
#include <string>

namespace gisk::core {

/// Explicit representation of a Spatial Reference System (SRS).
/// Invariant (GIS-K-CONST-001 §8): A coordinate system is NEVER assumed when absent.
struct SpatialReferenceInfo {
    bool has_crs = false;
    std::string name;
    std::optional<std::string> authority; // e.g. "EPSG:31982"
    std::string wkt2;
    bool is_projected = false;
    bool is_geographic = false;
    std::string linear_unit_name;
    double linear_unit_to_meters = 1.0;
    std::string angular_unit_name;
    double angular_unit_to_radians = 0.0;
    std::string axis_mapping_strategy;
};

/// Extracts explicit SRS metadata from a GDAL/OGR spatial reference.
/// If `srs` is nullptr or empty, returns SpatialReferenceInfo with `has_crs = false`.
[[nodiscard]] SpatialReferenceInfo extract_spatial_ref(const OGRSpatialReference* srs);

/// Checks whether two spatial references are equivalent (both must be present).
[[nodiscard]] bool are_spatial_refs_compatible(const OGRSpatialReference* a,
                                               const OGRSpatialReference* b);

} // namespace gisk::core
