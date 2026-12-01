#include "gisk/ops/inspect.hpp"
#include "gisk/ops/raster_block.hpp"
#include "test_helpers.hpp"

#include <gtest/gtest.h>

TEST(InspectRaster, ReadsMetadataAndCrs) {
    gisk::test::TempDir tmp("gisk_inspect");
    const auto tif = tmp.path() / "sample.tif";

    // 4x4 raster, 10m pixel size in UTM 22S (EPSG:31982)
    std::vector<std::uint8_t> pixels(16, 1);
    pixels[0] = 255; // nodata
    gisk::test::create_test_geotiff(
        tif, 4, 4, pixels, 31982,
        {500000.0, 10.0, 0.0, 7000000.0, 0.0, -10.0},
        255.0);

    auto res = gisk::ops::inspect_raster(tif, {.compute_statistics = true});
    ASSERT_TRUE(res.has_value()) << res.error().format();

    EXPECT_EQ(res->driver_short_name, "GTiff");
    EXPECT_EQ(res->width, 4);
    EXPECT_EQ(res->height, 4);
    EXPECT_EQ(res->band_count, 1);
    EXPECT_TRUE(res->has_geotransform);
    EXPECT_DOUBLE_EQ(res->pixel_width, 10.0);
    EXPECT_DOUBLE_EQ(res->pixel_height, 10.0);
    EXPECT_DOUBLE_EQ(res->extent.min_x, 500000.0);
    EXPECT_DOUBLE_EQ(res->extent.max_x, 500040.0);
    EXPECT_DOUBLE_EQ(res->extent.min_y, 6999960.0);
    EXPECT_DOUBLE_EQ(res->extent.max_y, 7000000.0);
    EXPECT_TRUE(res->srs.has_crs);
    EXPECT_EQ(res->srs.authority, "EPSG:31982");
    ASSERT_EQ(res->bands.size(), 1u);
    EXPECT_EQ(res->bands[0].nodata_value, 255.0);
    EXPECT_EQ(res->sha256.size(), 64u);
}

TEST(InspectRaster, PreservesMissingCrs) {
    gisk::test::TempDir tmp("gisk_nocrs");
    const auto tif = tmp.path() / "nocrs.tif";

    std::vector<std::uint8_t> pixels(4, 1);
    gisk::test::create_test_geotiff(
        tif, 2, 2, pixels, 0,
        {0.0, 1.0, 0.0, 2.0, 0.0, -1.0});

    auto res = gisk::ops::inspect_raster(tif);
    ASSERT_TRUE(res.has_value());
    EXPECT_FALSE(res->srs.has_crs);
}

TEST(RasterBlock, MdspanWindowView) {
    gisk::test::TempDir tmp("gisk_mdspan");
    const auto tif = tmp.path() / "grid.tif";

    std::vector<std::uint8_t> pixels = {
        10, 20, 30,
        40, 50, 60
    };
    gisk::test::create_test_geotiff(
        tif, 3, 2, pixels, 31982,
        {500000.0, 1.0, 0.0, 7000000.0, 0.0, -1.0});

    gisk::core::ensure_gdal_registered();
    gisk::core::UniqueDataset ds(static_cast<GDALDataset*>(
        GDALOpenEx(tif.c_str(), GDAL_OF_RASTER | GDAL_OF_READONLY, nullptr, nullptr, nullptr)));
    ASSERT_TRUE(ds != nullptr);

    auto win = gisk::ops::read_raster_window<std::uint8_t>(ds->GetRasterBand(1), 0, 0, 3, 2);
    ASSERT_TRUE(win.has_value()) << win.error().format();

    const auto v = win->view();
    EXPECT_EQ((v[0, 0]), 10);
    EXPECT_EQ((v[0, 2]), 30);
    EXPECT_EQ((v[1, 1]), 50);
    EXPECT_EQ((v[1, 2]), 60);
}
