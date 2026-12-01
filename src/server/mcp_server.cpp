#include "gisk/server/mcp_server.hpp"
#include "gisk/core/catalog.hpp"
#include "gisk/core/integrity.hpp"
#include "gisk/ops/classify.hpp"
#include "gisk/ops/geometry.hpp"
#include "gisk/ops/inspect.hpp"
#include "gisk/ops/polygonize.hpp"
#include "gisk/ops/surface.hpp"
#include "gisk/version.hpp"

#include <format>
#include <string>

namespace gisk::server {

namespace {

nlohmann::json mcp_text_result(const nlohmann::json& payload, bool is_error = false) {
    return {
        {"content", nlohmann::json::array({
            {
                {"type", "text"},
                {"text", payload.dump(2)},
            }
        })},
        {"isError", is_error},
    };
}

nlohmann::json mcp_error_result(const Error& err) {
    return mcp_text_result({
        {"error", to_string(err.code)},
        {"message", err.message},
    }, true);
}

} // namespace

McpServer::McpServer(McpServerConfig config)
    : config_(std::move(config)), jobs_(2, 32) {}

nlohmann::json McpServer::list_tools() const {
    nlohmann::json tools = nlohmann::json::array();

    tools.push_back({
        {"name", "gisk_info"},
        {"description", "Query GIS-K identity, version, constitution ID, and GDAL runtime version."},
        {"inputSchema", {{"type", "object"}, {"properties", nlohmann::json::object()}}},
    });

    tools.push_back({
        {"name", "gisk_catalog"},
        {"description", "Query the GIS-K capability catalog, schemas, limits, and validation status."},
        {"inputSchema", {
            {"type", "object"},
            {"properties", {
                {"id", {{"type", "string"}, {"description", "Optional capability ID filter"}}},
            }},
        }},
    });

    for (const auto& cap : core::CapabilityCatalog::all()) {
        // Map "gisk.inspect_raster" -> "gisk_inspect_raster"
        std::string tool_name = cap.id;
        std::replace(tool_name.begin(), tool_name.end(), '.', '_');
        tools.push_back({
            {"name", std::move(tool_name)},
            {"description", cap.description},
            {"inputSchema", cap.input_schema},
        });
    }

    tools.push_back({
        {"name", "gisk_job_status"},
        {"description", "Query status and result of an asynchronous GIS-K job."},
        {"inputSchema", {
            {"type", "object"},
            {"required", {"job_id"}},
            {"properties", {{"job_id", {{"type", "string"}}}}},
        }},
    });

    tools.push_back({
        {"name", "gisk_job_cancel"},
        {"description", "Request cancellation of a queued or running GIS-K job."},
        {"inputSchema", {
            {"type", "object"},
            {"required", {"job_id"}},
            {"properties", {{"job_id", {{"type", "string"}}}}},
        }},
    });

    return {{"tools", std::move(tools)}};
}

nlohmann::json McpServer::call_tool(const std::string& name, const nlohmann::json& args) {
    auto check_path = [&](const std::filesystem::path& p) -> Result<void> {
        if (!core::is_path_within_roots(p, config_.allowed_roots)) {
            return make_error(ErrorCode::PathTraversalDenied,
                              std::format("Path '{}' is outside authorized roots", p.string()));
        }
        return {};
    };

    if (name == "gisk_info") {
        return mcp_text_result({
            {"service", "GIS-K"},
            {"version", kVersion},
            {"constitution_id", kConstitutionId},
            {"gdal_version", gdal_version()},
        });
    }

    if (name == "gisk_catalog") {
        if (args.contains("id") && args["id"].is_string()) {
            const auto id = args["id"].get<std::string>();
            if (auto found = core::CapabilityCatalog::find(id)) {
                return mcp_text_result(found->to_json());
            }
            return mcp_error_result(Error{ErrorCode::FileNotFound, "Capability ID not found"});
        }
        return mcp_text_result(core::CapabilityCatalog::to_json());
    }

    if (name == "gisk_inspect_raster") {
        if (!args.contains("path")) {
            return mcp_error_result(Error{ErrorCode::InvalidArgument, "Missing 'path'"});
        }
        const std::filesystem::path p = args["path"].get<std::string>();
        if (auto c = check_path(p); !c) return mcp_error_result(c.error());
        ops::InspectOptions opts;
        opts.compute_statistics = args.value("compute_statistics", false);
        auto res = ops::inspect_raster(p, opts);
        return res ? mcp_text_result(res->to_json()) : mcp_error_result(res.error());
    }

    if (name == "gisk_inspect_vector") {
        if (!args.contains("path")) {
            return mcp_error_result(Error{ErrorCode::InvalidArgument, "Missing 'path'"});
        }
        const std::filesystem::path p = args["path"].get<std::string>();
        if (auto c = check_path(p); !c) return mcp_error_result(c.error());
        auto res = ops::inspect_vector(p);
        return res ? mcp_text_result(res->to_json()) : mcp_error_result(res.error());
    }

    if (name == "gisk_validate_geometry") {
        if (!args.contains("path")) {
            return mcp_error_result(Error{ErrorCode::InvalidArgument, "Missing 'path'"});
        }
        const std::filesystem::path p = args["path"].get<std::string>();
        if (auto c = check_path(p); !c) return mcp_error_result(c.error());
        auto res = ops::validate_geometry(p, args.value("layer_name", ""));
        return res ? mcp_text_result(res->to_json()) : mcp_error_result(res.error());
    }

    if (name == "gisk_measure_vector") {
        if (!args.contains("path")) {
            return mcp_error_result(Error{ErrorCode::InvalidArgument, "Missing 'path'"});
        }
        const std::filesystem::path p = args["path"].get<std::string>();
        if (auto c = check_path(p); !c) return mcp_error_result(c.error());
        auto res = ops::measure_vector_layer(p, args.value("layer_name", ""));
        return res ? mcp_text_result(res->to_json()) : mcp_error_result(res.error());
    }

    if (name == "gisk_classify_raster") {
        if (!args.contains("input_raster") || !args.contains("output_mask")) {
            return mcp_error_result(Error{ErrorCode::InvalidArgument, "Missing 'input_raster' or 'output_mask'"});
        }
        const std::filesystem::path in_p = args["input_raster"].get<std::string>();
        const std::filesystem::path out_p = args["output_mask"].get<std::string>();
        if (auto c = check_path(in_p); !c) return mcp_error_result(c.error());
        if (auto c = check_path(out_p); !c) return mcp_error_result(c.error());

        ops::ClassifyOptions opts = ops::classify_options_from_json(args);
        opts.max_pixels = config_.max_pixels;
        if (opts.model_in_path) {
            if (auto c = check_path(*opts.model_in_path); !c) return mcp_error_result(c.error());
        }
        if (opts.model_out_path) {
            if (auto c = check_path(*opts.model_out_path); !c) return mcp_error_result(c.error());
        }

        if (args.value("async", false)) {
            auto jid = jobs_.submit("classify_raster", [in_p, out_p, opts](std::stop_token st) mutable -> Result<nlohmann::json> {
                opts.stop_token = st;
                auto r = ops::classify_raster(in_p, out_p, opts);
                if (!r) return std::unexpected(r.error());
                return r->to_json();
            });
            return jid
                ? mcp_text_result({{"job_id", *jid}, {"state", "queued"}})
                : mcp_error_result(jid.error());
        }
        auto res = ops::classify_raster(in_p, out_p, opts);
        return res ? mcp_text_result(res->to_json()) : mcp_error_result(res.error());
    }

    if (name == "gisk_polygonize") {
        if (!args.contains("input_raster") || !args.contains("output_vector")) {
            return mcp_error_result(Error{ErrorCode::InvalidArgument, "Missing 'input_raster' or 'output_vector'"});
        }
        const std::filesystem::path in_p = args["input_raster"].get<std::string>();
        const std::filesystem::path out_p = args["output_vector"].get<std::string>();
        if (auto c = check_path(in_p); !c) return mcp_error_result(c.error());
        if (auto c = check_path(out_p); !c) return mcp_error_result(c.error());

        ops::PolygonizeOptions opts;
        opts.band_index = args.value("band_index", 1);
        opts.exclude_zero = args.value("exclude_zero", true);
        opts.connectedness_8 = args.value("connectedness_8", false);
        opts.output_driver = args.value("output_driver", "GPKG");
        opts.validate_and_fix = args.value("validate_and_fix", true);
        opts.compute_metrics = args.value("compute_metrics", true);
        opts.max_pixels = config_.max_pixels;
        if (args.contains("reference_orthophoto") && args["reference_orthophoto"].is_string()) {
            const std::filesystem::path op = args["reference_orthophoto"].get<std::string>();
            if (!op.empty()) {
                if (auto c = check_path(op); !c) return mcp_error_result(c.error());
                opts.reference_orthophoto = op;
            }
        }

        auto res = ops::polygonize(in_p, out_p, opts);
        return res ? mcp_text_result(res->to_json()) : mcp_error_result(res.error());
    }

    if (name == "gisk_export_vector") {
        if (!args.contains("input_vector") || !args.contains("output_vector")) {
            return mcp_error_result(Error{ErrorCode::InvalidArgument, "Missing 'input_vector' or 'output_vector'"});
        }
        const std::filesystem::path in_p = args["input_vector"].get<std::string>();
        const std::filesystem::path out_p = args["output_vector"].get<std::string>();
        if (auto c = check_path(in_p); !c) return mcp_error_result(c.error());
        if (auto c = check_path(out_p); !c) return mcp_error_result(c.error());

        ops::ExportVectorOptions opts;
        opts.output_driver = args.value("output_driver", "GPKG");
        opts.layer_name = args.value("layer_name", "");
        auto res = ops::export_vector(in_p, out_p, opts);
        return res ? mcp_text_result(res->to_json()) : mcp_error_result(res.error());
    }

    if (name == "gisk_raster_diff") {
        if (!args.contains("raster_a") || !args.contains("raster_b") || !args.contains("output_raster")) {
            return mcp_error_result(Error{ErrorCode::InvalidArgument, "Missing 'raster_a', 'raster_b', or 'output_raster'"});
        }
        const std::filesystem::path ra = args["raster_a"].get<std::string>();
        const std::filesystem::path rb = args["raster_b"].get<std::string>();
        const std::filesystem::path out_p = args["output_raster"].get<std::string>();
        if (auto c = check_path(ra); !c) return mcp_error_result(c.error());
        if (auto c = check_path(rb); !c) return mcp_error_result(c.error());
        if (auto c = check_path(out_p); !c) return mcp_error_result(c.error());
        ops::RasterDiffOptions opts;
        opts.band_a = args.value("band_a", 1);
        opts.band_b = args.value("band_b", 1);
        if (args.contains("clamp_min") && !args["clamp_min"].is_null()) {
            opts.clamp_min = args["clamp_min"].get<double>();
        }
        opts.max_pixels = config_.max_pixels;
        auto res = ops::raster_diff(ra, rb, out_p, opts);
        return res ? mcp_text_result(res->to_json()) : mcp_error_result(res.error());
    }

    if (name == "gisk_zonal_stats") {
        if (!args.contains("input_vector") || !args.contains("value_raster") || !args.contains("output_vector")) {
            return mcp_error_result(Error{ErrorCode::InvalidArgument, "Missing 'input_vector', 'value_raster', or 'output_vector'"});
        }
        const std::filesystem::path iv = args["input_vector"].get<std::string>();
        const std::filesystem::path vr = args["value_raster"].get<std::string>();
        const std::filesystem::path out_p = args["output_vector"].get<std::string>();
        if (auto c = check_path(iv); !c) return mcp_error_result(c.error());
        if (auto c = check_path(vr); !c) return mcp_error_result(c.error());
        if (auto c = check_path(out_p); !c) return mcp_error_result(c.error());
        ops::ZonalStatsOptions opts;
        opts.band_index = args.value("band_index", 1);
        opts.field_prefix = args.value("field_prefix", "val");
        opts.compute_shape_index = args.value("compute_shape_index", true);
        auto res = ops::zonal_stats(iv, vr, out_p, opts);
        return res ? mcp_text_result(res->to_json()) : mcp_error_result(res.error());
    }

    if (name == "gisk_job_status") {
        const std::string jid = args.value("job_id", "");
        if (auto job = jobs_.get(jid)) {
            return mcp_text_result(job->to_json());
        }
        return mcp_error_result(Error{ErrorCode::FileNotFound, "Job not found"});
    }

    if (name == "gisk_job_cancel") {
        const std::string jid = args.value("job_id", "");
        return mcp_text_result({{"job_id", jid}, {"cancel_requested", jobs_.cancel(jid)}});
    }

    return mcp_error_result(Error{ErrorCode::InvalidArgument, std::format("Unknown tool: {}", name)});
}

std::optional<nlohmann::json> McpServer::handle_request(const nlohmann::json& req) {
    const std::string method = req.value("method", "");
    const bool has_id = req.contains("id") && !req["id"].is_null();

    if (method == "notifications/initialized" || !has_id) {
        return std::nullopt;
    }

    const auto id = req["id"];
    nlohmann::json result;

    if (method == "initialize") {
        result = {
            {"protocolVersion", "2024-11-05"},
            {"capabilities", {
                {"tools", {{"listChanged", false}}},
            }},
            {"serverInfo", {
                {"name", "gisk-mcp"},
                {"version", kVersion},
            }},
        };
    } else if (method == "tools/list") {
        result = list_tools();
    } else if (method == "tools/call") {
        const auto params = req.value("params", nlohmann::json::object());
        const std::string tool_name = params.value("name", "");
        const auto args = params.value("arguments", nlohmann::json::object());
        result = call_tool(tool_name, args);
    } else {
        return std::optional<nlohmann::json>{nlohmann::json{
            {"jsonrpc", "2.0"},
            {"id", id},
            {"error", {
                {"code", -32601},
                {"message", std::format("Method not found: {}", method)},
            }},
        }};
    }

    return std::optional<nlohmann::json>{nlohmann::json{
        {"jsonrpc", "2.0"},
        {"id", id},
        {"result", std::move(result)},
    }};
}

int McpServer::run_stdio(std::istream& in, std::ostream& out) {
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) {
            continue;
        }
        try {
            const auto req = nlohmann::json::parse(line);
            if (auto resp = handle_request(req)) {
                out << resp->dump() << '\n';
                out.flush();
            }
        } catch (const std::exception& e) {
            nlohmann::json err{
                {"jsonrpc", "2.0"},
                {"id", nullptr},
                {"error", {{"code", -32700}, {"message", e.what()}}},
            };
            out << err.dump() << '\n';
            out.flush();
        }
    }
    return 0;
}

} // namespace gisk::server
