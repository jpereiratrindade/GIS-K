#include "gisk/core/integrity.hpp"
#include "gisk/ops/geometry.hpp"
#include "gisk/ops/inspect.hpp"
#include "gisk/ops/polygonize.hpp"
#include "test_helpers.hpp"

#include <gtest/gtest.h>

TEST(PolygonizeExp001, EndToEndThematicMaskToGeoPackage) {
    gisk::test::TempDir tmp("gisk_exp001");
    const auto ortho_tif = tmp.path() / "orthophoto.tif";
    const auto mask_tif = tmp.path() / "thematic_mask.tif";
    const auto out_gpkg = tmp.path() / "arboreal_candidates.gpkg";
    const auto out_shp = tmp.path() / "arboreal_candidates.shp";

    // 4x4 grid, 10m pixel -> each pixel is 100 m2
    // Class 1 (arboreal_candidate): 2x2 block = 4 pixels = 400 m2, perimeter = 80 m
    // Class 0 (background): excluded via exclude_zero
    // Class 255 (NoData): excluded via mask band
    std::vector<std::uint8_t> mask_pixels = {
        1,   1,   0,   0,
        1,   1,   0,   0,
        0,   0, 255, 255,
        0,   0, 255, 255
    };
    const std::array<double, 6> gt = {500000.0, 10.0, 0.0, 7000000.0, 0.0, -10.0};

    gisk::test::create_test_geotiff(ortho_tif, 4, 4, std::vector<std::uint8_t>(16, 128), 31982, gt);
    gisk::test::create_test_geotiff(mask_tif, 4, 4, mask_pixels, 31982, gt, 255.0);

    const auto hash_before = gisk::core::sha256_file(mask_tif);
    ASSERT_TRUE(hash_before.has_value());

    gisk::ops::PolygonizeOptions opts;
    opts.exclude_zero = true;
    opts.reference_orthophoto = ortho_tif;
    opts.class_labels.emplace(1, "arboreal_candidate");

    auto res = gisk::ops::polygonize(mask_tif, out_gpkg, opts);
    ASSERT_TRUE(res.has_value()) << res.error().format();

    // Invariant: original input untouched
    const auto hash_after = gisk::core::sha256_file(mask_tif);
    ASSERT_TRUE(hash_after.has_value());
    EXPECT_EQ(*hash_before, *hash_after);

    EXPECT_EQ(res->polygon_count, 1);
    EXPECT_EQ(res->valid_geometry_count, 1);
    EXPECT_NEAR(res->total_area_m2, 400.0, 1e-6);
    EXPECT_NEAR(res->total_perimeter_m, 80.0, 1e-6);
    EXPECT_EQ(res->measurement_method, "planar_projected");
    EXPECT_EQ(res->srs.authority, "EPSG:31982");
    EXPECT_TRUE(res->manifest.success);
    EXPECT_EQ(res->manifest.inputs.size(), 2u);  // mask + reference_orthophoto
    EXPECT_EQ(res->manifest.outputs.size(), 1u); // gpkg

    // Validate output vector layer
    auto val = gisk::ops::validate_geometry(out_gpkg);
    ASSERT_TRUE(val.has_value()) << val.error().format();
    EXPECT_TRUE(val->all_valid());
    EXPECT_EQ(val->total_features, 1);

    // Inspect output vector
    auto vmeta = gisk::ops::inspect_vector(out_gpkg);
    ASSERT_TRUE(vmeta.has_value()) << vmeta.error().format();
    ASSERT_EQ(vmeta->layers.size(), 1u);
    EXPECT_EQ(vmeta->layers[0].srs.authority, "EPSG:31982");

    // Export to ESRI Shapefile
    auto exp = gisk::ops::export_vector(out_gpkg, out_shp, {.output_driver = "ESRI Shapefile"});
    ASSERT_TRUE(exp.has_value()) << exp.error().format();
    EXPECT_TRUE(std::filesystem::exists(out_shp));
}

TEST(PolygonizeInvariants, RejectsMissingCrs) {
    gisk::test::TempDir tmp("gisk_poly_nocrs");
    const auto mask_tif = tmp.path() / "nocrs.tif";
    const auto out_gpkg = tmp.path() / "out.gpkg";

    gisk::test::create_test_geotiff(
        mask_tif, 2, 2, {1, 1, 1, 1}, 0, {0.0, 1.0, 0.0, 2.0, 0.0, -1.0});

    auto res = gisk::ops::polygonize(mask_tif, out_gpkg);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, gisk::ErrorCode::MissingSpatialReference);
}

TEST(PolygonizeInvariants, RejectsAlignmentMismatch) {
    gisk::test::TempDir tmp("gisk_poly_align");
    const auto ortho_tif = tmp.path() / "ortho.tif";
    const auto mask_tif = tmp.path() / "mask.tif";
    const auto out_gpkg = tmp.path() / "out.gpkg";

    gisk::test::create_test_geotiff(
        ortho_tif, 4, 4, std::vector<std::uint8_t>(16, 1), 31982,
        {500000.0, 10.0, 0.0, 7000000.0, 0.0, -10.0});
    gisk::test::create_test_geotiff(
        mask_tif, 2, 2, {1, 1, 1, 1}, 31982,
        {500000.0, 10.0, 0.0, 7000000.0, 0.0, -10.0});

    gisk::ops::PolygonizeOptions opts;
    opts.reference_orthophoto = ortho_tif;

    auto res = gisk::ops::polygonize(mask_tif, out_gpkg, opts);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, gisk::ErrorCode::AlignmentMismatch);
}

TEST(GeometryMeasurement, GeographicCrsUsesGeodesicMethod) {
    OGRSpatialReference wgs84;
    ASSERT_EQ(wgs84.importFromEPSG(4326), OGRERR_NONE);
    wgs84.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);

    // 0.01 x 0.01 degree polygon near equator
    OGRPolygon poly;
    OGRLinearRing ring;
    ring.addPoint(0.0, 0.0);
    ring.addPoint(0.01, 0.0);
    ring.addPoint(0.01, 0.01);
    ring.addPoint(0.0, 0.01);
    ring.addPoint(0.0, 0.0);
    poly.addRing(&ring);

    auto area = gisk::ops::calculate_area(poly, &wgs84);
    ASSERT_TRUE(area.has_value()) << area.error().format();
    EXPECT_EQ(area->method, "geodesic_ellipsoidal");
    EXPECT_EQ(area->unit, "m2");
    // ~1.11km x 1.11km ~ 1.23e6 m2
    EXPECT_GT(area->value, 1.2e6);
    EXPECT_LT(area->value, 1.3e6);

    auto perim = gisk::ops::calculate_perimeter(poly, &wgs84);
    ASSERT_TRUE(perim.has_value()) << perim.error().format();
    EXPECT_EQ(perim->method, "geodesic_ellipsoidal");
    EXPECT_EQ(perim->unit, "m");
    EXPECT_GT(perim->value, 4300.0);
    EXPECT_LT(perim->value, 4600.0);
}
