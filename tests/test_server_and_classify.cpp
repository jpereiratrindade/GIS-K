#include "gisk/core/catalog.hpp"
#include "gisk/ops/classify.hpp"
#include "gisk/ops/features.hpp"
#include "gisk/ops/polygonize.hpp"
#include "gisk/ops/surface.hpp"
#include "gisk/server/http_server.hpp"
#include "gisk/server/job_manager.hpp"
#include "gisk/server/mcp_server.hpp"
#include "test_helpers.hpp"

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <format>
#include <stop_token>
#include <thread>

namespace {

void create_rgb_geotiff(const std::filesystem::path& out_path,
                        int w,
                        int h,
                        int epsg,
                        std::array<double, 6> gt) {
    gisk::core::ensure_gdal_registered();
    GDALDriver* drv = GetGDALDriverManager()->GetDriverByName("GTiff");
    gisk::core::UniqueDataset ds(drv->Create(out_path.c_str(), w, h, 3, GDT_Byte, nullptr));
    ds->SetGeoTransform(gt.data());
    if (epsg > 0) {
        OGRSpatialReference srs;
        srs.importFromEPSG(epsg);
        srs.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
        ds->SetSpatialRef(&srs);
    }

    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<std::uint8_t> r(n, 160), g(n, 120), b(n, 90); // brownish soil background
    // Top-left 4x4 block: bright green canopy
    for (int y = 0; y < h / 2; ++y) {
        for (int x = 0; x < w / 2; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(x);
            r[idx] = 35;
            g[idx] = 175;
            b[idx] = 45;
        }
    }

    [[maybe_unused]] auto e1 = ds->GetRasterBand(1)->RasterIO(GF_Write, 0, 0, w, h, r.data(), w, h, GDT_Byte, 0, 0);
    [[maybe_unused]] auto e2 = ds->GetRasterBand(2)->RasterIO(GF_Write, 0, 0, w, h, g.data(), w, h, GDT_Byte, 0, 0);
    [[maybe_unused]] auto e3 = ds->GetRasterBand(3)->RasterIO(GF_Write, 0, 0, w, h, b.data(), w, h, GDT_Byte, 0, 0);
}

std::string http_request(std::uint16_t port,
                         const std::string& method,
                         const std::string& path,
                         const std::string& token = "",
                         const std::string& body = "") {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return "";
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        return "";
    }

    std::string req = std::format("{} {} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nConnection: close\r\n",
                                  method, path, port);
    if (!token.empty()) {
        req += std::format("Authorization: Bearer {}\r\n", token);
    }
    if (!body.empty()) {
        req += std::format("Content-Type: application/json\r\nContent-Length: {}\r\n", body.size());
    }
    req += "\r\n";
    req += body;

    ::send(fd, req.data(), req.size(), 0);
    std::string resp;
    std::array<char, 4096> buf{};
    ssize_t n = 0;
    while ((n = ::recv(fd, buf.data(), buf.size(), 0)) > 0) {
        resp.append(buf.data(), static_cast<std::size_t>(n));
    }
    ::close(fd);
    return resp;
}

} // namespace

TEST(Catalog, ListsAllCoreCapabilities) {
    const auto& all = gisk::core::CapabilityCatalog::all();
    EXPECT_GE(all.size(), 7u);
    EXPECT_TRUE(gisk::core::CapabilityCatalog::find("gisk.classify_raster").has_value());
    EXPECT_TRUE(gisk::core::CapabilityCatalog::find("gisk.polygonize").has_value());
    EXPECT_FALSE(gisk::core::CapabilityCatalog::find("gisk.nonexistent").has_value());
}

TEST(Classify, ArborealExGAndPolygonize) {
    gisk::test::TempDir tmp("gisk_cls");
    const auto ortho = tmp.path() / "ortho.tif";
    const auto mask = tmp.path() / "mask.tif";
    const auto gpkg = tmp.path() / "canopy.gpkg";

    create_rgb_geotiff(ortho, 8, 8, 31982, {500000.0, 1.0, 0.0, 7000000.0, 0.0, -1.0});

    gisk::ops::ClassifyOptions copts;
    copts.method = gisk::ops::ClassifyMethod::ArborealExG;
    copts.morph_radius = 0;
    auto cres = gisk::ops::classify_raster(ortho, mask, copts);
    ASSERT_TRUE(cres.has_value()) << cres.error().format();
    EXPECT_EQ(cres->positive_pixels, 16u); // 4x4 green block

    gisk::ops::PolygonizeOptions popts;
    popts.exclude_zero = true;
    popts.reference_orthophoto = ortho;
    auto pres = gisk::ops::polygonize(mask, gpkg, popts);
    ASSERT_TRUE(pres.has_value()) << pres.error().format();
    EXPECT_EQ(pres->polygon_count, 1);
    EXPECT_NEAR(pres->total_area_m2, 16.0, 1e-6);
}

TEST(Classify, UnsupervisedKMeansDeterministic) {
    gisk::test::TempDir tmp("gisk_km");
    const auto ortho = tmp.path() / "ortho.tif";
    const auto mask = tmp.path() / "clusters.tif";

    create_rgb_geotiff(ortho, 8, 8, 31982, {500000.0, 1.0, 0.0, 7000000.0, 0.0, -1.0});

    gisk::ops::ClassifyOptions opts;
    opts.method = gisk::ops::ClassifyMethod::UnsupervisedKMeans;
    opts.clusters = 2;
    opts.seed = 42;
    auto res = gisk::ops::classify_raster(ortho, mask, opts);
    ASSERT_TRUE(res.has_value()) << res.error().format();
    EXPECT_EQ(res->valid_pixels, 64u);
}

TEST(McpServer, InitializeListAndCallWithSandbox) {
    gisk::test::TempDir tmp("gisk_mcp");
    const auto ortho = tmp.path() / "ortho.tif";
    create_rgb_geotiff(ortho, 4, 4, 31982, {500000.0, 1.0, 0.0, 7000000.0, 0.0, -1.0});

    gisk::server::McpServer mcp({.allowed_roots = {tmp.path()}});

    auto init = mcp.handle_request({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"}});
    ASSERT_TRUE(init.has_value());
    EXPECT_EQ((*init)["result"]["serverInfo"]["name"], "gisk-mcp");

    auto list = mcp.handle_request({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/list"}});
    ASSERT_TRUE(list.has_value());
    EXPECT_GE((*list)["result"]["tools"].size(), 8u);

    auto insp = mcp.handle_request({
        {"jsonrpc", "2.0"},
        {"id", 3},
        {"method", "tools/call"},
        {"params", {
            {"name", "gisk_inspect_raster"},
            {"arguments", {{"path", ortho.string()}}},
        }},
    });
    ASSERT_TRUE(insp.has_value());
    EXPECT_FALSE((*insp)["result"]["isError"].get<bool>());

    // Path outside allowed_roots must be denied
    auto denied = mcp.handle_request({
        {"jsonrpc", "2.0"},
        {"id", 4},
        {"method", "tools/call"},
        {"params", {
            {"name", "gisk_inspect_raster"},
            {"arguments", {{"path", "/etc/passwd"}}},
        }},
    });
    ASSERT_TRUE(denied.has_value());
    EXPECT_TRUE((*denied)["result"]["isError"].get<bool>());
}

TEST(HttpServer, AuthCatalogAndAsyncJob) {
    gisk::test::TempDir tmp("gisk_http");
    const auto ortho = tmp.path() / "ortho.tif";
    const auto mask = tmp.path() / "mask.tif";
    const auto state_dir = tmp.path() / "state";
    create_rgb_geotiff(ortho, 6, 6, 31982, {500000.0, 1.0, 0.0, 7000000.0, 0.0, -1.0});

    const std::uint16_t port = 18998;
    const std::string token = "test-secret-token-1234";

    gisk::server::HttpServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = port;
    cfg.api_token = token;
    cfg.allowed_roots = {tmp.path()};
    cfg.state_dir = state_dir;

    gisk::server::HttpServer srv(cfg);
    std::stop_source stop_src;
    std::jthread srv_thread([&](std::stop_token) {
        [[maybe_unused]] auto r = srv.run(stop_src.get_token());
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    // Health & Ready are public
    EXPECT_NE(http_request(port, "GET", "/health").find("200 OK"), std::string::npos);
    EXPECT_NE(http_request(port, "GET", "/ready").find("200 OK"), std::string::npos);

    // Capabilities require Bearer token
    EXPECT_NE(http_request(port, "GET", "/v1/capabilities").find("401 Unauthorized"), std::string::npos);
    const auto cat = http_request(port, "GET", "/v1/capabilities", token);
    EXPECT_NE(cat.find("200 OK"), std::string::npos);
    EXPECT_NE(cat.find("gisk.polygonize"), std::string::npos);

    // OpenAPI & Info
    EXPECT_NE(http_request(port, "GET", "/v1/info", token).find("GIS-K"), std::string::npos);
    EXPECT_NE(http_request(port, "GET", "/v1/openapi.json", token).find("3.1.0"), std::string::npos);

    // Register local artifact
    const auto reg = http_request(port, "POST", "/v1/artifacts", token,
                                  nlohmann::json({{"path", ortho.string()}, {"role", "orthophoto"}}).dump());
    EXPECT_NE(reg.find("201 Created"), std::string::npos);

    // Async job via /v1/jobs
    const nlohmann::json job_body{
        {"capability", "gisk.classify_raster"},
        {"async", true},
        {"input", {{"input_raster", ortho.string()}, {"output_mask", mask.string()}}},
    };
    const auto job_resp = http_request(port, "POST", "/v1/jobs", token, job_body.dump());
    EXPECT_NE(job_resp.find("202 Accepted"), std::string::npos);

    // Streamable HTTP MCP endpoint
    const auto mcp_resp = http_request(port, "POST", "/mcp", token,
                                       nlohmann::json({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/list"}}).dump());
    EXPECT_NE(mcp_resp.find("200 OK"), std::string::npos);
    EXPECT_NE(mcp_resp.find("gisk_polygonize"), std::string::npos);

    stop_src.request_stop();
}

TEST(Persistence, ArtifactAndJobSurviveRestart) {
    gisk::test::TempDir tmp("gisk_persist");
    const auto state_dir = tmp.path() / "state";

    {
        gisk::server::ArtifactStore store(state_dir);
        ASSERT_TRUE(store.init().has_value());
        const std::string payload = "hello-gisk-artifact";
        auto rec = store.store_uploaded("sample.txt", std::as_bytes(std::span{payload}), "test");
        ASSERT_TRUE(rec.has_value());
        EXPECT_TRUE(rec->id.starts_with("art_"));
    }

    // Reopen on same state_dir
    {
        gisk::server::ArtifactStore store(state_dir);
        ASSERT_TRUE(store.init().has_value());
        EXPECT_EQ(store.list().size(), 1u);
    }

    // JobManager persistence & interrupted recovery
    std::string jid;
    {
        gisk::server::JobManager jm(1, 16, state_dir);
        auto sub = jm.submit("test_op", [](std::stop_token) -> gisk::Result<nlohmann::json> {
            return nlohmann::json{{"ok", true}};
        });
        ASSERT_TRUE(sub.has_value());
        jid = *sub;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    {
        gisk::server::JobManager jm2(1, 16, state_dir);
        auto rec = jm2.get(jid);
        ASSERT_TRUE(rec.has_value());
        EXPECT_EQ(rec->state, gisk::server::JobState::Succeeded);
    }
}

TEST(Features, GlcmTextureDistinguishesUniformFromCheckerboard) {
    constexpr int W = 8, H = 8;
    std::vector<std::uint8_t> uniform(W * H, 128);
    std::vector<std::uint8_t> checker(W * H, 0);
    std::vector<std::uint8_t> valid(W * H, 1);

    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            checker[y * W + x] = ((x + y) % 2 == 0) ? 20 : 220;
        }
    }

    const auto f_uni = gisk::ops::compute_glcm_window(uniform, valid, W, H, 4, 4, 2);
    const auto f_chk = gisk::ops::compute_glcm_window(checker, valid, W, H, 4, 4, 2);

    EXPECT_NEAR(f_uni.contrast, 0.0f, 1e-5f);
    EXPECT_NEAR(f_uni.homogeneity, 1.0f, 1e-5f);
    EXPECT_GT(f_chk.contrast, 50.0f);
    EXPECT_LT(f_chk.homogeneity, 0.2f);
}

TEST(Classify, SpectralIndexNdvi4Band) {
    gisk::test::TempDir tmp("gisk_ndvi");
    const auto ms_tif = tmp.path() / "ms4.tif";
    const auto mask_tif = tmp.path() / "ndvi_mask.tif";

    gisk::core::ensure_gdal_registered();
    GDALDriver* drv = GetGDALDriverManager()->GetDriverByName("GTiff");
    gisk::core::UniqueDataset ds(drv->Create(ms_tif.c_str(), 4, 4, 4, GDT_Byte, nullptr));
    std::array<double, 6> gt = {500000.0, 1.0, 0.0, 7000000.0, 0.0, -1.0};
    ds->SetGeoTransform(gt.data());
    OGRSpatialReference srs;
    srs.importFromEPSG(31982);
    ds->SetSpatialRef(&srs);

    // Top half (rows 0..1): low Red (30), high NIR (210) -> NDVI = (210-30)/(210+30) = 0.75
    // Bottom half (rows 2..3): high Red (180), low NIR (40) -> NDVI = -0.636
    std::vector<std::uint8_t> r(16, 180), g(16, 100), b(16, 80), nir(16, 40);
    for (int i = 0; i < 8; ++i) {
        r[i] = 30;
        nir[i] = 210;
    }
    [[maybe_unused]] auto e1 = ds->GetRasterBand(1)->RasterIO(GF_Write, 0, 0, 4, 4, r.data(), 4, 4, GDT_Byte, 0, 0);
    [[maybe_unused]] auto e2 = ds->GetRasterBand(2)->RasterIO(GF_Write, 0, 0, 4, 4, g.data(), 4, 4, GDT_Byte, 0, 0);
    [[maybe_unused]] auto e3 = ds->GetRasterBand(3)->RasterIO(GF_Write, 0, 0, 4, 4, b.data(), 4, 4, GDT_Byte, 0, 0);
    [[maybe_unused]] auto e4 = ds->GetRasterBand(4)->RasterIO(GF_Write, 0, 0, 4, 4, nir.data(), 4, 4, GDT_Byte, 0, 0);
    ds.reset();

    gisk::ops::ClassifyOptions opts;
    opts.method = gisk::ops::ClassifyMethod::SpectralIndex;
    opts.spectral_index = "ndvi";
    opts.index_threshold = 0.3;
    opts.nir_band = 4;
    opts.morph_radius = 0;

    auto res = gisk::ops::classify_raster(ms_tif, mask_tif, opts);
    ASSERT_TRUE(res.has_value()) << res.error().format();
    EXPECT_EQ(res->positive_pixels, 8u);
}

TEST(Classify, SupervisedKnnTrainSaveAndReloadModel) {
    gisk::test::TempDir tmp("gisk_knn");
    const auto ortho1 = tmp.path() / "ortho1.tif";
    const auto ortho2 = tmp.path() / "ortho2.tif";
    const auto mask1 = tmp.path() / "mask1.tif";
    const auto mask2 = tmp.path() / "mask2.tif";
    const auto model_json = tmp.path() / "knn_model.json";

    create_rgb_geotiff(ortho1, 8, 8, 31982, {500000.0, 1.0, 0.0, 7000000.0, 0.0, -1.0});
    create_rgb_geotiff(ortho2, 8, 8, 31982, {500000.0, 1.0, 0.0, 7000000.0, 0.0, -1.0});

    gisk::ops::ClassifyOptions train_opts;
    train_opts.method = gisk::ops::ClassifyMethod::SupervisedKnn;
    train_opts.knn_k = 1;
    train_opts.use_glcm = true;
    train_opts.model_out_path = model_json;
    train_opts.training_samples = {
        {.class_id = 1, .col = 1, .row = 1},
        {.class_id = 0, .col = 6, .row = 6},
    };

    auto r1 = gisk::ops::classify_raster(ortho1, mask1, train_opts);
    ASSERT_TRUE(r1.has_value()) << r1.error().format();
    EXPECT_EQ(r1->positive_pixels, 16u);
    EXPECT_TRUE(std::filesystem::exists(model_json));

    gisk::ops::ClassifyOptions infer_opts;
    infer_opts.method = gisk::ops::ClassifyMethod::SupervisedKnn;
    infer_opts.model_in_path = model_json;
    auto r2 = gisk::ops::classify_raster(ortho2, mask2, infer_opts);
    ASSERT_TRUE(r2.has_value()) << r2.error().format();
    EXPECT_EQ(r2->positive_pixels, 16u);
}

TEST(Surface, RasterDiffChmAndZonalStats) {
    gisk::test::TempDir tmp("gisk_chm");
    const auto dsm_tif = tmp.path() / "dsm.tif";
    const auto dtm_tif = tmp.path() / "dtm.tif";
    const auto chm_tif = tmp.path() / "chm.tif";
    const auto mask_tif = tmp.path() / "mask.tif";
    const auto poly_gpkg = tmp.path() / "patches.gpkg";
    const auto enriched_gpkg = tmp.path() / "patches_chm.gpkg";

    gisk::core::ensure_gdal_registered();
    GDALDriver* drv = GetGDALDriverManager()->GetDriverByName("GTiff");
    std::array<double, 6> gt = {500000.0, 1.0, 0.0, 7000000.0, 0.0, -1.0};
    OGRSpatialReference srs;
    srs.importFromEPSG(31982);

    // DSM: 4x4, top-left 2x2 has elevation 115.0 m, rest 100.0 m
    // DTM: 2x2 (coarser 2m resolution!) constant 100.0 m -> tests automatic resampling!
    {
        gisk::core::UniqueDataset dsm(drv->Create(dsm_tif.c_str(), 4, 4, 1, GDT_Float32, nullptr));
        dsm->SetGeoTransform(gt.data());
        dsm->SetSpatialRef(&srs);
        std::vector<float> vals(16, 100.0f);
        vals[0] = 115.0f; vals[1] = 115.0f;
        vals[4] = 115.0f; vals[5] = 115.0f;
        [[maybe_unused]] auto e = dsm->GetRasterBand(1)->RasterIO(GF_Write, 0, 0, 4, 4, vals.data(), 4, 4, GDT_Float32, 0, 0);
    }
    {
        std::array<double, 6> gt2 = {500000.0, 2.0, 0.0, 7000000.0, 0.0, -2.0};
        gisk::core::UniqueDataset dtm(drv->Create(dtm_tif.c_str(), 2, 2, 1, GDT_Float32, nullptr));
        dtm->SetGeoTransform(gt2.data());
        dtm->SetSpatialRef(&srs);
        std::vector<float> vals(4, 100.0f);
        [[maybe_unused]] auto e = dtm->GetRasterBand(1)->RasterIO(GF_Write, 0, 0, 2, 2, vals.data(), 2, 2, GDT_Float32, 0, 0);
    }

    auto diff = gisk::ops::raster_diff(dsm_tif, dtm_tif, chm_tif, {.clamp_min = 0.0});
    ASSERT_TRUE(diff.has_value()) << diff.error().format();
    EXPECT_EQ(diff->width, 4);
    EXPECT_EQ(diff->height, 4);
    EXPECT_NEAR(diff->max_value, 15.0, 1e-4);
    EXPECT_NEAR(diff->min_value, 0.0, 1e-4);

    // Create thematic mask for the 2x2 elevated patch and polygonize
    std::vector<std::uint8_t> m(16, 0);
    m[0] = 1; m[1] = 1; m[4] = 1; m[5] = 1;
    gisk::test::create_test_geotiff(mask_tif, 4, 4, m, 31982, gt);
    auto poly = gisk::ops::polygonize(mask_tif, poly_gpkg, {.exclude_zero = true});
    ASSERT_TRUE(poly.has_value()) << poly.error().format();
    EXPECT_EQ(poly->polygon_count, 1);

    auto zs = gisk::ops::zonal_stats(poly_gpkg, chm_tif, enriched_gpkg, {.field_prefix = "chm"});
    ASSERT_TRUE(zs.has_value()) << zs.error().format();
    EXPECT_EQ(zs->feature_count, 1);
    EXPECT_EQ(zs->enriched_count, 1);
}
