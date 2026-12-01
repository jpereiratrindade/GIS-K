#include "gisk/core/error.hpp"
#include "gisk/core/integrity.hpp"
#include "gisk/core/provenance.hpp"
#include "gisk/core/raii.hpp"
#include "gisk/core/spatial_ref.hpp"
#include "gisk/version.hpp"
#include "test_helpers.hpp"

#include <gtest/gtest.h>

#include <fstream>
#include <string>

TEST(CoreIntegrity, Sha256KnownVector) {
    const std::string msg = "abc";
    const auto span = std::as_bytes(std::span{msg});
    auto digest = gisk::core::sha256_bytes(span);
    ASSERT_TRUE(digest.has_value());
    EXPECT_EQ(*digest, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(CoreIntegrity, PathValidationAndTraversalGuard) {
    gisk::test::TempDir tmp("gisk_sec");
    const auto allowed = tmp.path() / "sandbox";
    std::filesystem::create_directories(allowed);

    const auto inside = allowed / "data.txt";
    {
        std::ofstream f(inside);
        f << "hello";
    }

    const auto outside = tmp.path() / "secret.txt";
    {
        std::ofstream f(outside);
        f << "secret";
    }

    auto ok = gisk::core::validate_input_path(inside, allowed);
    EXPECT_TRUE(ok.has_value());

    auto denied = gisk::core::validate_input_path(outside, allowed);
    ASSERT_FALSE(denied.has_value());
    EXPECT_EQ(denied.error().code, gisk::ErrorCode::PathTraversalDenied);

    auto traversal = gisk::core::validate_output_path(allowed / ".." / "escape.gpkg", allowed);
    ASSERT_FALSE(traversal.has_value());
    EXPECT_EQ(traversal.error().code, gisk::ErrorCode::PathTraversalDenied);
}

TEST(CoreSpatialRef, NeverAssumesAbsentCrs) {
    const auto info_null = gisk::core::extract_spatial_ref(nullptr);
    EXPECT_FALSE(info_null.has_crs);

    OGRSpatialReference empty;
    const auto info_empty = gisk::core::extract_spatial_ref(&empty);
    EXPECT_FALSE(info_empty.has_crs);
}

TEST(CoreSpatialRef, ExtractsProjectedAndGeographic) {
    OGRSpatialReference utm;
    ASSERT_EQ(utm.importFromEPSG(31982), OGRERR_NONE);
    const auto utm_info = gisk::core::extract_spatial_ref(&utm);
    EXPECT_TRUE(utm_info.has_crs);
    EXPECT_TRUE(utm_info.is_projected);
    EXPECT_FALSE(utm_info.is_geographic);
    EXPECT_EQ(utm_info.authority, "EPSG:31982");
    EXPECT_NEAR(utm_info.linear_unit_to_meters, 1.0, 1e-9);

    OGRSpatialReference geo;
    ASSERT_EQ(geo.importFromEPSG(4326), OGRERR_NONE);
    const auto geo_info = gisk::core::extract_spatial_ref(&geo);
    EXPECT_TRUE(geo_info.has_crs);
    EXPECT_FALSE(geo_info.is_projected);
    EXPECT_TRUE(geo_info.is_geographic);
    EXPECT_EQ(geo_info.authority, "EPSG:4326");
}

TEST(CoreProvenance, ManifestSerialization) {
    gisk::core::ExecutionManifest m;
    m.operation = "inspect_raster";
    m.gisk_version = "0.1.0";
    m.gdal_version = std::string(gisk::gdal_version());
    m.timestamp_utc = gisk::core::current_utc_iso8601();
    m.success = true;
    m.parameters.emplace("compute_statistics", "false");

    const auto j = m.to_json();
    EXPECT_EQ(j["operation"], "inspect_raster");
    EXPECT_EQ(j["constitution_id"], "GIS-K-CONST-001");
    EXPECT_TRUE(j["success"].get<bool>());
    EXPECT_EQ(j["parameters"]["compute_statistics"], "false");
}
