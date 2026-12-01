#include "gisk/core/catalog.hpp"
#include "gisk/ops/classify.hpp"
#include "gisk/ops/geometry.hpp"
#include "gisk/ops/inspect.hpp"
#include "gisk/ops/polygonize.hpp"
#include "gisk/ops/surface.hpp"
#include "gisk/server/http_server.hpp"
#include "gisk/server/mcp_server.hpp"
#include "gisk/version.hpp"

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <print>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::stop_source* g_serve_stop = nullptr;

void signal_handler(int) {
    if (g_serve_stop != nullptr) {
        g_serve_stop->request_stop();
    }
}

void print_usage() {
    std::println("GIS-K v{} ({}) — Geographic Information System Kernel",
                 gisk::kVersion, gisk::kConstitutionId);
    std::println("GDAL runtime: {}", gisk::gdal_version());
    std::println("\nUsage:");
    std::println("  gisk catalog");
    std::println("  gisk inspect-raster <path> [--stats]");
    std::println("  gisk inspect-vector <path>");
    std::println("  gisk classify <input_raster> <output_mask> [options]");
    std::println("       --method <name>      arboreal_exg | unsupervised_kmeans (default: arboreal_exg)");
    std::println("       --exg <val>          ExG threshold (default: 0.08)");
    std::println("       --ngrdi <val>        NGRDI threshold (default: 0.0)");
    std::println("       --morph-radius <N>   Opening/closing radius px (default: 1)");
    std::println("       --clusters <N>       K-means clusters (default: 3)");
    std::println("       --seed <N>           PRNG seed (default: 42)");
    std::println("       --manifest <path>    Write execution manifest JSON");
    std::println("  gisk polygonize <mask_raster> <output_vector> [options]");
    std::println("       --band <N>           Band index (default: 1)");
    std::println("       --driver <name>      Output OGR driver (default: GPKG)");
    std::println("       --exclude-zero       Exclude class value 0");
    std::println("       --8connected         Use 8-connectedness instead of 4");
    std::println("       --ortho <path>       Verify spatial alignment with reference orthophoto");
    std::println("       --manifest <path>    Write execution manifest JSON");
    std::println("  gisk validate-geometry <vector_path> [--layer <name>]");
    std::println("  gisk measure <vector_path> [--layer <name>]");
    std::println("  gisk export-vector <input_vector> <output_vector> [--driver <name>] [--layer <name>]");
    std::println("  gisk raster-diff <raster_a> <raster_b> <output_raster> [--clamp-min <val>]");
    std::println("  gisk zonal-stats <input_vector> <value_raster> <output_vector> [--prefix <name>]");
    std::println("  gisk serve [options]");
    std::println("       --host <ip>          Bind host (default: 127.0.0.1)");
    std::println("       --port <port>        Bind port (default: 8098)");
    std::println("       --token <tok>        API Bearer token (or GISK_API_TOKEN env)");
    std::println("       --token-file <path>  Write active token to file (0600)");
    std::println("       --allowed-root <dir> Authorize root directory (repeatable)");
    std::println("       --state-dir <dir>    Persistent SQLite/artifacts dir (default: /tmp/gisk_state)");
    std::println("       --workers <N>        Async worker threads (default: 2)");
    std::println("  gisk mcp [--allowed-root <dir>]...");
    std::println("  gisk --version | --help");
}

int handle_error(const gisk::Error& err) {
    std::println(stderr, "Error: {}", err.format());
    return 1;
}

} // namespace

int main(int argc, char* argv[]) {
    const std::span<char*> args(argv, static_cast<std::size_t>(argc));
    if (args.size() < 2) {
        print_usage();
        return 1;
    }

    const std::string_view cmd(args[1]);
    if (cmd == "--help" || cmd == "-h") {
        print_usage();
        return 0;
    }
    if (cmd == "--version" || cmd == "-v") {
        std::println("GIS-K {} (GDAL {})", gisk::kVersion, gisk::gdal_version());
        return 0;
    }

    if (cmd == "catalog") {
        std::println("{}", gisk::core::CapabilityCatalog::to_json().dump(2));
        return 0;
    }

    if (cmd == "inspect-raster") {
        if (args.size() < 3) {
            std::println(stderr, "Missing raster path");
            return 1;
        }
        gisk::ops::InspectOptions opts;
        for (std::size_t i = 3; i < args.size(); ++i) {
            if (std::string_view(args[i]) == "--stats") {
                opts.compute_statistics = true;
            }
        }
        auto res = gisk::ops::inspect_raster(args[2], opts);
        if (!res) {
            return handle_error(res.error());
        }
        std::println("{}", res->to_json().dump(2));
        return 0;
    }

    if (cmd == "inspect-vector") {
        if (args.size() < 3) {
            std::println(stderr, "Missing vector path");
            return 1;
        }
        auto res = gisk::ops::inspect_vector(args[2]);
        if (!res) {
            return handle_error(res.error());
        }
        std::println("{}", res->to_json().dump(2));
        return 0;
    }

    if (cmd == "classify") {
        if (args.size() < 4) {
            std::println(stderr, "Usage: gisk classify <input_raster> <output_mask> [options]");
            return 1;
        }
        gisk::ops::ClassifyOptions opts;
        std::string manifest_path;
        for (std::size_t i = 4; i < args.size(); ++i) {
            const std::string_view flag(args[i]);
            if (flag == "--method" && i + 1 < args.size()) {
                const std::string_view m(args[++i]);
                if (m == "unsupervised_kmeans") {
                    opts.method = gisk::ops::ClassifyMethod::UnsupervisedKMeans;
                } else if (m == "spectral_index") {
                    opts.method = gisk::ops::ClassifyMethod::SpectralIndex;
                } else if (m == "supervised_knn") {
                    opts.method = gisk::ops::ClassifyMethod::SupervisedKnn;
                } else {
                    opts.method = gisk::ops::ClassifyMethod::ArborealExG;
                }
            } else if (flag == "--index" && i + 1 < args.size()) {
                opts.spectral_index = args[++i];
            } else if (flag == "--threshold" && i + 1 < args.size()) {
                opts.index_threshold = std::stod(args[++i]);
            } else if (flag == "--nir-band" && i + 1 < args.size()) {
                opts.nir_band = std::stoi(args[++i]);
            } else if (flag == "--exg" && i + 1 < args.size()) {
                opts.exg_threshold = std::stod(args[++i]);
            } else if (flag == "--ngrdi" && i + 1 < args.size()) {
                opts.ngrdi_threshold = std::stod(args[++i]);
            } else if (flag == "--morph-radius" && i + 1 < args.size()) {
                opts.morph_radius = std::stoi(args[++i]);
            } else if (flag == "--clusters" && i + 1 < args.size()) {
                opts.clusters = std::stoi(args[++i]);
            } else if (flag == "--seed" && i + 1 < args.size()) {
                opts.seed = std::stoull(args[++i]);
            } else if (flag == "--k" && i + 1 < args.size()) {
                opts.knn_k = std::stoi(args[++i]);
            } else if (flag == "--glcm") {
                opts.use_glcm = true;
            } else if (flag == "--model-in" && i + 1 < args.size()) {
                opts.model_in_path = args[++i];
            } else if (flag == "--model-out" && i + 1 < args.size()) {
                opts.model_out_path = args[++i];
            } else if (flag == "--samples" && i + 1 < args.size()) {
                std::ifstream sf(args[++i]);
                if (sf.is_open()) {
                    nlohmann::json sj = nlohmann::json::parse(sf);
                    for (const auto& s : sj) {
                        opts.training_samples.push_back(gisk::ops::TrainingSample{
                            .class_id = static_cast<std::uint8_t>(s.value("class_id", 1)),
                            .col = s.value("col", -1),
                            .row = s.value("row", -1),
                            .x = s.value("x", 0.0),
                            .y = s.value("y", 0.0),
                        });
                    }
                }
            } else if (flag == "--manifest" && i + 1 < args.size()) {
                manifest_path = args[++i];
            }
        }
        auto res = gisk::ops::classify_raster(args[2], args[3], opts);
        if (!res) {
            return handle_error(res.error());
        }
        if (!manifest_path.empty()) {
            if (auto mres = res->manifest.write_json(manifest_path); !mres) {
                return handle_error(mres.error());
            }
        }
        std::println("{}", res->to_json().dump(2));
        return 0;
    }

    if (cmd == "polygonize") {
        if (args.size() < 4) {
            std::println(stderr, "Usage: gisk polygonize <mask_raster> <output_vector> [options]");
            return 1;
        }
        gisk::ops::PolygonizeOptions opts;
        std::string manifest_path;
        for (std::size_t i = 4; i < args.size(); ++i) {
            const std::string_view flag(args[i]);
            if (flag == "--exclude-zero") {
                opts.exclude_zero = true;
            } else if (flag == "--8connected") {
                opts.connectedness_8 = true;
            } else if (flag == "--band" && i + 1 < args.size()) {
                opts.band_index = std::stoi(args[++i]);
            } else if (flag == "--driver" && i + 1 < args.size()) {
                opts.output_driver = args[++i];
            } else if (flag == "--ortho" && i + 1 < args.size()) {
                opts.reference_orthophoto = args[++i];
            } else if (flag == "--min-area-m2" && i + 1 < args.size()) {
                opts.min_area_m2 = std::stod(args[++i]);
            } else if (flag == "--manifest" && i + 1 < args.size()) {
                manifest_path = args[++i];
            }
        }

        auto res = gisk::ops::polygonize(args[2], args[3], opts);
        if (!res) {
            return handle_error(res.error());
        }
        if (!manifest_path.empty()) {
            if (auto mres = res->manifest.write_json(manifest_path); !mres) {
                return handle_error(mres.error());
            }
        }
        std::println("{}", res->to_json().dump(2));
        return 0;
    }

    if (cmd == "validate-geometry") {
        if (args.size() < 3) {
            std::println(stderr, "Missing vector path");
            return 1;
        }
        std::string layer;
        if (args.size() >= 5 && std::string_view(args[3]) == "--layer") {
            layer = args[4];
        }
        auto res = gisk::ops::validate_geometry(args[2], layer);
        if (!res) {
            return handle_error(res.error());
        }
        std::println("{}", res->to_json().dump(2));
        return res->all_valid() ? 0 : 2;
    }

    if (cmd == "measure") {
        if (args.size() < 3) {
            std::println(stderr, "Missing vector path");
            return 1;
        }
        std::string layer;
        if (args.size() >= 5 && std::string_view(args[3]) == "--layer") {
            layer = args[4];
        }
        auto res = gisk::ops::measure_vector_layer(args[2], layer);
        if (!res) {
            return handle_error(res.error());
        }
        std::println("{}", res->to_json().dump(2));
        return 0;
    }

    if (cmd == "export-vector") {
        if (args.size() < 4) {
            std::println(stderr, "Usage: gisk export-vector <input_vector> <output_vector> [--driver <name>] [--layer <name>]");
            return 1;
        }
        gisk::ops::ExportVectorOptions opts;
        for (std::size_t i = 4; i + 1 < args.size(); ++i) {
            const std::string_view flag(args[i]);
            if (flag == "--driver") {
                opts.output_driver = args[++i];
            } else if (flag == "--layer") {
                opts.layer_name = args[++i];
            }
        }
        auto res = gisk::ops::export_vector(args[2], args[3], opts);
        if (!res) {
            return handle_error(res.error());
        }
        std::println("{}", res->to_json().dump(2));
        return 0;
    }

    if (cmd == "raster-diff") {
        if (args.size() < 5) {
            std::println(stderr, "Usage: gisk raster-diff <raster_a> <raster_b> <output_raster> [--clamp-min <val>]");
            return 1;
        }
        gisk::ops::RasterDiffOptions opts;
        for (std::size_t i = 5; i + 1 < args.size(); ++i) {
            if (std::string_view(args[i]) == "--clamp-min") {
                opts.clamp_min = std::stod(args[++i]);
            }
        }
        auto res = gisk::ops::raster_diff(args[2], args[3], args[4], opts);
        if (!res) {
            return handle_error(res.error());
        }
        std::println("{}", res->to_json().dump(2));
        return 0;
    }

    if (cmd == "zonal-stats") {
        if (args.size() < 5) {
            std::println(stderr, "Usage: gisk zonal-stats <input_vector> <value_raster> <output_vector> [--prefix <name>]");
            return 1;
        }
        gisk::ops::ZonalStatsOptions opts;
        for (std::size_t i = 5; i + 1 < args.size(); ++i) {
            if (std::string_view(args[i]) == "--prefix") {
                opts.field_prefix = args[++i];
            }
        }
        auto res = gisk::ops::zonal_stats(args[2], args[3], args[4], opts);
        if (!res) {
            return handle_error(res.error());
        }
        std::println("{}", res->to_json().dump(2));
        return 0;
    }

    if (cmd == "serve") {
        gisk::server::HttpServerConfig cfg;
        if (const char* env_tok = std::getenv("GISK_API_TOKEN"); env_tok != nullptr) {
            cfg.api_token = env_tok;
        }
        std::string token_file;
        for (std::size_t i = 2; i < args.size(); ++i) {
            const std::string_view flag(args[i]);
            if (flag == "--host" && i + 1 < args.size()) {
                cfg.host = args[++i];
            } else if (flag == "--port" && i + 1 < args.size()) {
                cfg.port = static_cast<std::uint16_t>(std::stoi(args[++i]));
            } else if (flag == "--token" && i + 1 < args.size()) {
                cfg.api_token = args[++i];
            } else if (flag == "--token-file" && i + 1 < args.size()) {
                token_file = args[++i];
            } else if (flag == "--allowed-root" && i + 1 < args.size()) {
                cfg.allowed_roots.emplace_back(args[++i]);
            } else if (flag == "--state-dir" && i + 1 < args.size()) {
                cfg.state_dir = args[++i];
            } else if (flag == "--workers" && i + 1 < args.size()) {
                cfg.worker_threads = static_cast<std::size_t>(std::stoul(args[++i]));
            } else if (flag == "--max-pixels" && i + 1 < args.size()) {
                cfg.max_pixels = std::stoull(args[++i]);
            }
        }
        if (cfg.allowed_roots.empty()) {
            cfg.allowed_roots.push_back(std::filesystem::current_path());
        }

        gisk::server::HttpServer srv(cfg);
        if (!token_file.empty()) {
            std::ofstream tf(token_file, std::ios::trunc);
            if (tf.is_open()) {
                tf << srv.config().api_token << '\n';
                std::filesystem::permissions(
                    token_file,
                    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                    std::filesystem::perm_options::replace);
            }
        }

        std::println(stderr, "GIS-K REST server listening on http://{}:{}", srv.config().host, srv.config().port);
        std::println(stderr, "GIS-K API token: {}", srv.config().api_token);
        for (const auto& r : srv.config().allowed_roots) {
            std::println(stderr, "Authorized root: {}", r.string());
        }

        std::stop_source stop_src;
        g_serve_stop = &stop_src;
        std::signal(SIGINT, signal_handler);
        std::signal(SIGTERM, signal_handler);

        auto res = srv.run(stop_src.get_token());
        g_serve_stop = nullptr;
        if (!res) {
            return handle_error(res.error());
        }
        return 0;
    }

    if (cmd == "mcp") {
        gisk::server::McpServerConfig cfg;
        for (std::size_t i = 2; i < args.size(); ++i) {
            if (std::string_view(args[i]) == "--allowed-root" && i + 1 < args.size()) {
                cfg.allowed_roots.emplace_back(args[++i]);
            }
        }
        if (cfg.allowed_roots.empty()) {
            cfg.allowed_roots.push_back(std::filesystem::current_path());
        }
        gisk::server::McpServer mcp(std::move(cfg));
        return mcp.run_stdio(std::cin, std::cout);
    }

    std::println(stderr, "Unknown command: {}", cmd);
    print_usage();
    return 1;
}
