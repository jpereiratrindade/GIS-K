#include "gisk/core/spatial_ref.hpp"

#include <cpl_conv.h>

#include <format>
#include <memory>

namespace gisk::core {

namespace {

struct CplStringDeleter {
    void operator()(char* p) const noexcept {
        if (p != nullptr) {
            CPLFree(p);
        }
    }
};
using UniqueCplString = std::unique_ptr<char, CplStringDeleter>;

std::string axis_strategy_to_string(OSRAxisMappingStrategy strategy) {
    switch (strategy) {
        case OAMS_TRADITIONAL_GIS_ORDER: return "TRADITIONAL_GIS_ORDER";
        case OAMS_AUTHORITY_COMPLIANT:   return "AUTHORITY_COMPLIANT";
        case OAMS_CUSTOM:                return "CUSTOM";
    }
    return "UNKNOWN";
}

} // namespace

SpatialReferenceInfo extract_spatial_ref(const OGRSpatialReference* srs) {
    SpatialReferenceInfo info;
    if (srs == nullptr || srs->IsEmpty()) {
        info.has_crs = false;
        return info;
    }

    info.has_crs = true;
    if (const char* name = srs->GetName(); name != nullptr) {
        info.name = name;
    }

    const char* auth_name = srs->GetAuthorityName(nullptr);
    const char* auth_code = srs->GetAuthorityCode(nullptr);
    if (auth_name != nullptr && auth_code != nullptr) {
        info.authority = std::format("{}:{}", auth_name, auth_code);
    }

    char* wkt_raw = nullptr;
    const char* const wkt_opts[] = {"FORMAT=WKT2_2019", nullptr};
    if (srs->exportToWkt(&wkt_raw, wkt_opts) == OGRERR_NONE && wkt_raw != nullptr) {
        UniqueCplString wkt_guard(wkt_raw);
        info.wkt2 = wkt_raw;
    }

    info.is_projected = srs->IsProjected() != 0;
    info.is_geographic = srs->IsGeographic() != 0;

    if (info.is_projected) {
        const char* unit_name = nullptr;
        info.linear_unit_to_meters = srs->GetLinearUnits(&unit_name);
        if (unit_name != nullptr) {
            info.linear_unit_name = unit_name;
        }
    }

    if (info.is_geographic) {
        const char* ang_name = nullptr;
        info.angular_unit_to_radians = srs->GetAngularUnits(&ang_name);
        if (ang_name != nullptr) {
            info.angular_unit_name = ang_name;
        }
    }

    info.axis_mapping_strategy = axis_strategy_to_string(srs->GetAxisMappingStrategy());
    return info;
}

bool are_spatial_refs_compatible(const OGRSpatialReference* a,
                                 const OGRSpatialReference* b) {
    if (a == nullptr || b == nullptr || a->IsEmpty() || b->IsEmpty()) {
        return false;
    }
    return a->IsSame(b) != 0;
}

} // namespace gisk::core
