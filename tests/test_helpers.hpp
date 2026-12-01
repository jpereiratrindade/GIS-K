#pragma once

#include "gisk/core/raii.hpp"

#include <gdal_priv.h>
#include <ogr_spatialref.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace gisk::test {

class TempDir {
public:
    explicit TempDir(const std::string& prefix) {
        auto base = std::filesystem::temp_directory_path() / (prefix + "_XXXXXX");
        std::string tmpl = base.string();
        if (mkdtemp(tmpl.data()) != nullptr) {
            path_ = tmpl;
        }
    }

    ~TempDir() {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

inline void create_test_geotiff(
    const std::filesystem::path& out_path,
    int width,
    int height,
    const std::vector<std::uint8_t>& pixels,
    int epsg_code, // 0 = no CRS
    std::array<double, 6> geotransform,
    std::optional<double> nodata = std::nullopt) {
    core::ensure_gdal_registered();

    GDALDriver* drv = GetGDALDriverManager()->GetDriverByName("GTiff");
    core::UniqueDataset ds(drv->Create(out_path.c_str(), width, height, 1, GDT_Byte, nullptr));

    ds->SetGeoTransform(geotransform.data());
    if (epsg_code > 0) {
        OGRSpatialReference srs;
        srs.importFromEPSG(epsg_code);
        srs.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
        ds->SetSpatialRef(&srs);
    }

    GDALRasterBand* band = ds->GetRasterBand(1);
    if (nodata) {
        band->SetNoDataValue(*nodata);
    }
    [[maybe_unused]] const auto err = band->RasterIO(
        GF_Write, 0, 0, width, height,
        const_cast<std::uint8_t*>(pixels.data()),
        width, height, GDT_Byte, 0, 0);
}

} // namespace gisk::test
