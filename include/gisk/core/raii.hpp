#pragma once

#include <gdal.h>
#include <gdal_priv.h>
#include <ogr_api.h>
#include <ogr_feature.h>
#include <ogr_geometry.h>
#include <ogr_spatialref.h>

#include <memory>
#include <mutex>

namespace gisk::core {

/// Thread-safe one-time GDAL/OGR driver registration guard.
inline void ensure_gdal_registered() {
    static std::once_flag flag;
    std::call_once(flag, []() {
        GDALAllRegister();
        OGRRegisterAll();
    });
}

struct DatasetDeleter {
    void operator()(GDALDataset* ds) const noexcept {
        if (ds != nullptr) {
            GDALClose(ds);
        }
    }
};
using UniqueDataset = std::unique_ptr<GDALDataset, DatasetDeleter>;

struct FeatureDeleter {
    void operator()(OGRFeature* f) const noexcept {
        if (f != nullptr) {
            OGRFeature::DestroyFeature(f);
        }
    }
};
using UniqueFeature = std::unique_ptr<OGRFeature, FeatureDeleter>;

struct GeometryDeleter {
    void operator()(OGRGeometry* g) const noexcept {
        if (g != nullptr) {
            OGRGeometryFactory::destroyGeometry(g);
        }
    }
};
using UniqueGeometry = std::unique_ptr<OGRGeometry, GeometryDeleter>;

struct SpatialRefDeleter {
    void operator()(OGRSpatialReference* srs) const noexcept {
        if (srs != nullptr) {
            srs->Release();
        }
    }
};
using UniqueSpatialRef = std::unique_ptr<OGRSpatialReference, SpatialRefDeleter>;

struct CoordTransformDeleter {
    void operator()(OGRCoordinateTransformation* ct) const noexcept {
        if (ct != nullptr) {
            OGRCoordinateTransformation::DestroyCT(ct);
        }
    }
};
using UniqueCoordTransform = std::unique_ptr<OGRCoordinateTransformation, CoordTransformDeleter>;

} // namespace gisk::core
