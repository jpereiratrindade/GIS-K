#include "gisk/ops/geometry.hpp"
#include "gisk/ops/inspect.hpp"
#include "gisk/ops/polygonize.hpp"
#include "gisk/version.hpp"

#include <print>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

void print_usage() {
    std::println("GIS-K v{} ({}) — Geographic Information System Kernel",
                 gisk::kVersion, gisk::kConstitutionId);
    std::println("GDAL runtime: {}", gisk::gdal_version());
    std::println("\nUsage:");
    std::println("  gisk inspect-raster <path> [--stats]");
    std::println("  gisk inspect-vector <path>");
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

    if (cmd == "polygonize") {
        if (args.size() < 4) {
            std::println(stderr, "Usage: gisk polygonize <mask_raster> <output_vector> [options]");
            return 1;
        }
        gisk::ops::PolygonizeOptions opts;
        std::string manifest_path;
        for (std::size_t i = 3; i + 1 <= args.size() - 1; ++i) {
            const std::string_view flag(args[i + 1]);
            if (flag == "--exclude-zero") {
                opts.exclude_zero = true;
            } else if (flag == "--8connected") {
                opts.connectedness_8 = true;
            } else if (flag == "--band" && i + 2 < args.size()) {
                opts.band_index = std::stoi(args[i + 2]);
                ++i;
            } else if (flag == "--driver" && i + 2 < args.size()) {
                opts.output_driver = args[i + 2];
                ++i;
            } else if (flag == "--ortho" && i + 2 < args.size()) {
                opts.reference_orthophoto = args[i + 2];
                ++i;
            } else if (flag == "--manifest" && i + 2 < args.size()) {
                manifest_path = args[i + 2];
                ++i;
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

    std::println(stderr, "Unknown command: {}", cmd);
    print_usage();
    return 1;
}
