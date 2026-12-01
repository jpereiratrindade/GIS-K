#include "gisk/server/http_server.hpp"
#include "gisk/core/catalog.hpp"
#include "gisk/core/integrity.hpp"
#include "gisk/core/provenance.hpp"
#include "gisk/ops/classify.hpp"
#include "gisk/ops/geometry.hpp"
#include "gisk/ops/inspect.hpp"
#include "gisk/ops/polygonize.hpp"
#include "gisk/ops/surface.hpp"
#include "gisk/server/preview.hpp"
#include "gisk/version.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <format>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

namespace gisk::server {

namespace {

constexpr std::size_t kMaxRequestBytes = 32 * 1024 * 1024; // 32 MiB (allows GeoTIFF/GPKG upload)

struct HttpRequest {
    std::string method;
    std::string path;
    std::string query;
    std::flat_map<std::string, std::string> headers;
    std::string body;
};

struct HttpResponse {
    int status = 200;
    std::string content_type = "application/json; charset=utf-8";
    std::string body;
    std::string extra_headers;
};

std::string to_lower(std::string_view sv) {
    std::string out(sv);
    std::ranges::transform(out, out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

std::string trim(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
        sv.remove_suffix(1);
    }
    return std::string(sv);
}

std::string url_decode(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (std::size_t i = 0; i < sv.size(); ++i) {
        if (sv[i] == '%' && i + 2 < sv.size()) {
            unsigned int val = 0;
            std::istringstream iss(std::string(sv.substr(i + 1, 2)));
            if (iss >> std::hex >> val) {
                out.push_back(static_cast<char>(val));
                i += 2;
                continue;
            }
        } else if (sv[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(sv[i]);
    }
    return out;
}

std::flat_map<std::string, std::string> parse_query(std::string_view q) {
    std::flat_map<std::string, std::string> params;
    while (!q.empty()) {
        const auto amp = q.find('&');
        const auto part = (amp == std::string_view::npos) ? q : q.substr(0, amp);
        if (const auto eq = part.find('='); eq != std::string_view::npos) {
            params.emplace(url_decode(part.substr(0, eq)), url_decode(part.substr(eq + 1)));
        } else if (!part.empty()) {
            params.emplace(url_decode(part), "");
        }
        if (amp == std::string_view::npos) {
            break;
        }
        q.remove_prefix(amp + 1);
    }
    return params;
}

std::optional<std::vector<std::byte>> base64_decode(std::string_view b64) {
    std::string clean;
    clean.reserve(b64.size());
    for (const char c : b64) {
        if (!std::isspace(static_cast<unsigned char>(c))) {
            clean.push_back(c);
        }
    }
    if (clean.empty()) {
        return std::vector<std::byte>{};
    }
    if (clean.size() % 4 != 0) {
        return std::nullopt;
    }
    std::vector<std::byte> out((clean.size() / 4) * 3);
    const int dec_len = EVP_DecodeBlock(
        reinterpret_cast<unsigned char*>(out.data()),
        reinterpret_cast<const unsigned char*>(clean.data()),
        static_cast<int>(clean.size()));
    if (dec_len < 0) {
        return std::nullopt;
    }
    std::size_t actual = static_cast<std::size_t>(dec_len);
    if (clean.size() >= 1 && clean[clean.size() - 1] == '=') actual--;
    if (clean.size() >= 2 && clean[clean.size() - 2] == '=') actual--;
    out.resize(actual);
    return out;
}

std::string status_text(int code) {
    switch (code) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 413: return "Payload Too Large";
        case 422: return "Unprocessable Entity";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
    }
    return "OK";
}

int error_to_http_status(ErrorCode code) {
    switch (code) {
        case ErrorCode::InvalidArgument:
        case ErrorCode::InvalidPath:
        case ErrorCode::UnsupportedFormat:
        case ErrorCode::MissingSpatialReference:
        case ErrorCode::AlignmentMismatch:
        case ErrorCode::InvalidGeometry:
            return 422;
        case ErrorCode::PathTraversalDenied:
            return 403;
        case ErrorCode::FileNotFound:
            return 404;
        case ErrorCode::ResourceLimitExceeded:
            return 429;
        default:
            return 500;
    }
}

HttpResponse json_response(int status, const nlohmann::json& j) {
    return HttpResponse{
        .status = status,
        .content_type = "application/json; charset=utf-8",
        .body = j.dump(2),
        .extra_headers = "",
    };
}

HttpResponse error_response(const Error& err) {
    return json_response(error_to_http_status(err.code), {
        {"error", to_string(err.code)},
        {"message", err.message},
    });
}

bool constant_time_equal(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

bool send_all(int fd, std::string_view data) {
    std::size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

bool read_http_request(int fd, HttpRequest& req, int& err_status) {
    std::string buf;
    buf.reserve(4096);
    std::array<char, 8192> chunk{};
    std::size_t header_end = std::string::npos;

    while (header_end == std::string::npos) {
        const ssize_t n = ::recv(fd, chunk.data(), chunk.size(), 0);
        if (n <= 0) {
            return false;
        }
        buf.append(chunk.data(), static_cast<std::size_t>(n));
        if (buf.size() > 65536 && buf.find("\r\n\r\n") == std::string::npos) {
            err_status = 400;
            return false;
        }
        header_end = buf.find("\r\n\r\n");
    }

    const std::string_view hdr_block(buf.data(), header_end);
    const auto first_crlf = hdr_block.find("\r\n");
    const auto req_line = (first_crlf == std::string_view::npos) ? hdr_block : hdr_block.substr(0, first_crlf);

    const auto sp1 = req_line.find(' ');
    const auto sp2 = (sp1 == std::string_view::npos) ? std::string_view::npos : req_line.find(' ', sp1 + 1);
    if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
        err_status = 400;
        return false;
    }

    req.method = std::string(req_line.substr(0, sp1));
    const auto target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
    if (const auto qpos = target.find('?'); qpos != std::string_view::npos) {
        req.path = std::string(target.substr(0, qpos));
        req.query = std::string(target.substr(qpos + 1));
    } else {
        req.path = std::string(target);
    }

    std::size_t pos = (first_crlf == std::string_view::npos) ? hdr_block.size() : first_crlf + 2;
    while (pos < hdr_block.size()) {
        const auto next = hdr_block.find("\r\n", pos);
        const auto line = (next == std::string_view::npos) ? hdr_block.substr(pos) : hdr_block.substr(pos, next - pos);
        if (const auto colon = line.find(':'); colon != std::string_view::npos) {
            req.headers.emplace(to_lower(trim(line.substr(0, colon))),
                                trim(line.substr(colon + 1)));
        }
        if (next == std::string_view::npos) {
            break;
        }
        pos = next + 2;
    }

    std::size_t content_length = 0;
    if (auto it = req.headers.find("content-length"); it != req.headers.end()) {
        try {
            content_length = std::stoull(it->second);
        } catch (...) {
            err_status = 400;
            return false;
        }
    }

    if (content_length > kMaxRequestBytes) {
        err_status = 413;
        return false;
    }

    const std::size_t body_start = header_end + 4;
    req.body = buf.substr(body_start);
    while (req.body.size() < content_length) {
        const ssize_t n = ::recv(fd, chunk.data(), chunk.size(), 0);
        if (n <= 0) {
            return false;
        }
        req.body.append(chunk.data(), static_cast<std::size_t>(n));
        if (req.body.size() > kMaxRequestBytes) {
            err_status = 413;
            return false;
        }
    }
    if (req.body.size() > content_length) {
        req.body.resize(content_length);
    }
    return true;
}

nlohmann::json build_openapi_spec() {
    return {
        {"openapi", "3.1.0"},
        {"info", {
            {"title", "GIS-K REST API"},
            {"version", kVersion},
            {"description", "Autonomous geospatial computation kernel REST API (GIS-K-DEV-002)."},
            {"license", {{"name", "GPL-3.0"}}},
        }},
        {"components", {
            {"securitySchemes", {
                {"bearerAuth", {
                    {"type", "http"},
                    {"scheme", "bearer"},
                }},
            }},
        }},
        {"security", nlohmann::json::array({{{"bearerAuth", nlohmann::json::array()}}})},
        {"paths", {
            {"/health", {{"get", {{"summary", "Liveness check"}, {"security", nlohmann::json::array()}}}}},
            {"/ready", {{"get", {{"summary", "Operational readiness check"}, {"security", nlohmann::json::array()}}}}},
            {"/v1/info", {{"get", {{"summary", "Identity and runtime versions"}}}}},
            {"/v1/capabilities", {{"get", {{"summary", "List geospatial capability catalog"}}}}},
            {"/v1/capabilities/{id}", {{"get", {{"summary", "Get single capability contract"}}}}},
            {"/v1/artifacts", {
                {"get", {{"summary", "List registered/uploaded artifacts"}}},
                {"post", {{"summary", "Register local authorized artifact or upload remote artifact"}}},
            }},
            {"/v1/artifacts/{id}", {{"get", {{"summary", "Get artifact metadata and integrity hash"}}}}},
            {"/v1/artifacts/{id}/download", {{"get", {{"summary", "Download artifact file or sidecar"}}}}},
            {"/v1/jobs", {
                {"get", {{"summary", "List jobs"}}},
                {"post", {{"summary", "Submit synchronous or asynchronous capability execution"}}},
            }},
            {"/v1/jobs/{id}", {{"get", {{"summary", "Get job status"}}}}},
            {"/v1/jobs/{id}/results", {{"get", {{"summary", "Get job execution results"}}}}},
            {"/v1/jobs/{id}/manifest", {{"get", {{"summary", "Get job provenance manifest"}}}}},
            {"/v1/jobs/{id}/cancel", {{"post", {{"summary", "Request job cancellation"}}}}},
            {"/mcp", {{"post", {{"summary", "Streamable HTTP MCP JSON-RPC 2.0 endpoint"}}}}},
        }},
    };
}

} // namespace

HttpServer::HttpServer(HttpServerConfig config)
    : config_(std::move(config)),
      artifacts_(config_.state_dir),
      jobs_(config_.worker_threads, 64, config_.state_dir),
      mcp_({.allowed_roots = config_.allowed_roots, .max_pixels = config_.max_pixels}) {
    if (config_.api_token.empty()) {
        config_.api_token = generate_token();
    }
    [[maybe_unused]] auto init_res = artifacts_.init();
}

HttpServer::~HttpServer() = default;

std::string HttpServer::generate_token() {
    std::array<unsigned char, 32> bytes{};
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
        return "gisk-fallback-token";
    }
    std::string out;
    out.reserve(64);
    for (const unsigned char b : bytes) {
        std::format_to(std::back_inserter(out), "{:02x}", b);
    }
    return out;
}

Result<nlohmann::json> HttpServer::execute_capability(
    const std::string& cap_id,
    const nlohmann::json& input,
    std::stop_token st) {
    if (cap_id == "gisk.inspect_raster") {
        if (!input.contains("path")) {
            return make_error(ErrorCode::InvalidArgument, "Missing 'path'");
        }
        auto resolved = artifacts_.resolve_input(input["path"].get<std::string>(), config_.allowed_roots);
        if (!resolved) return std::unexpected(resolved.error());
        ops::InspectOptions opts;
        opts.compute_statistics = input.value("compute_statistics", false);
        auto res = ops::inspect_raster(*resolved, opts);
        if (!res) return std::unexpected(res.error());
        return res->to_json();
    }

    if (cap_id == "gisk.inspect_vector") {
        if (!input.contains("path")) {
            return make_error(ErrorCode::InvalidArgument, "Missing 'path'");
        }
        auto resolved = artifacts_.resolve_input(input["path"].get<std::string>(), config_.allowed_roots);
        if (!resolved) return std::unexpected(resolved.error());
        auto res = ops::inspect_vector(*resolved);
        if (!res) return std::unexpected(res.error());
        return res->to_json();
    }

    if (cap_id == "gisk.validate_geometry") {
        if (!input.contains("path")) {
            return make_error(ErrorCode::InvalidArgument, "Missing 'path'");
        }
        auto resolved = artifacts_.resolve_input(input["path"].get<std::string>(), config_.allowed_roots);
        if (!resolved) return std::unexpected(resolved.error());
        auto res = ops::validate_geometry(*resolved, input.value("layer_name", ""));
        if (!res) return std::unexpected(res.error());
        return res->to_json();
    }

    if (cap_id == "gisk.measure_vector") {
        if (!input.contains("path")) {
            return make_error(ErrorCode::InvalidArgument, "Missing 'path'");
        }
        auto resolved = artifacts_.resolve_input(input["path"].get<std::string>(), config_.allowed_roots);
        if (!resolved) return std::unexpected(resolved.error());
        auto res = ops::measure_vector_layer(*resolved, input.value("layer_name", ""));
        if (!res) return std::unexpected(res.error());
        return res->to_json();
    }

    if (cap_id == "gisk.classify_raster") {
        if (!input.contains("input_raster")) {
            return make_error(ErrorCode::InvalidArgument, "Missing 'input_raster'");
        }
        auto in_p = artifacts_.resolve_input(input["input_raster"].get<std::string>(), config_.allowed_roots);
        if (!in_p) return std::unexpected(in_p.error());

        std::filesystem::path out_p;
        if (input.contains("output_mask") && !input["output_mask"].get<std::string>().empty()) {
            out_p = input["output_mask"].get<std::string>();
            if (!core::is_path_within_roots(out_p, config_.allowed_roots)) {
                return make_error(ErrorCode::PathTraversalDenied, "output_mask outside allowed_roots");
            }
        } else {
            out_p = artifacts_.allocate_output_path("thematic_mask.tif");
        }

        ops::ClassifyOptions opts = ops::classify_options_from_json(input);
        opts.max_pixels = config_.max_pixels;
        opts.stop_token = st;
        if (opts.model_in_path) {
            auto m_in = artifacts_.resolve_input(opts.model_in_path->string(), config_.allowed_roots);
            if (!m_in) return std::unexpected(m_in.error());
            opts.model_in_path = *m_in;
        }
        if (opts.model_out_path && !core::is_path_within_roots(*opts.model_out_path, config_.allowed_roots)) {
            return make_error(ErrorCode::PathTraversalDenied, "model_out_path outside allowed_roots");
        }

        auto res = ops::classify_raster(*in_p, out_p, opts);
        if (!res) return std::unexpected(res.error());

        nlohmann::json j = res->to_json();
        if (auto art = artifacts_.register_local(out_p, "thematic_mask", "GeoTIFF", config_.allowed_roots)) {
            j["output_artifact"] = art->to_json();
        }
        return j;
    }

    if (cap_id == "gisk.polygonize") {
        if (!input.contains("input_raster")) {
            return make_error(ErrorCode::InvalidArgument, "Missing 'input_raster'");
        }
        auto in_p = artifacts_.resolve_input(input["input_raster"].get<std::string>(), config_.allowed_roots);
        if (!in_p) return std::unexpected(in_p.error());

        ops::PolygonizeOptions opts;
        opts.band_index = input.value("band_index", 1);
        opts.connectedness_8 = input.value("connectedness_8", false);
        opts.exclude_zero = input.value("exclude_zero", true);
        opts.output_driver = input.value("output_driver", "GPKG");
        opts.validate_and_fix = input.value("validate_and_fix", true);
        opts.compute_metrics = input.value("compute_metrics", true);
        opts.min_area_m2 = input.value("min_area_m2", 0.0);
        opts.max_pixels = config_.max_pixels;

        if (input.contains("reference_orthophoto") && input["reference_orthophoto"].is_string()) {
            const std::string rp = input["reference_orthophoto"].get<std::string>();
            if (!rp.empty()) {
                auto ref_p = artifacts_.resolve_input(rp, config_.allowed_roots);
                if (!ref_p) return std::unexpected(ref_p.error());
                opts.reference_orthophoto = *ref_p;
            }
        }

        std::filesystem::path out_p;
        if (input.contains("output_vector") && !input["output_vector"].get<std::string>().empty()) {
            out_p = input["output_vector"].get<std::string>();
            if (!core::is_path_within_roots(out_p, config_.allowed_roots)) {
                return make_error(ErrorCode::PathTraversalDenied, "output_vector outside allowed_roots");
            }
        } else {
            const std::string ext = (opts.output_driver == "GeoJSON") ? ".geojson"
                                  : (opts.output_driver == "ESRI Shapefile") ? ".shp"
                                  : ".gpkg";
            out_p = artifacts_.allocate_output_path("polygons" + ext);
        }

        auto res = ops::polygonize(*in_p, out_p, opts);
        if (!res) return std::unexpected(res.error());

        nlohmann::json j = res->to_json();
        if (auto art = artifacts_.register_local(out_p, "output_vector", opts.output_driver, config_.allowed_roots)) {
            j["output_artifact"] = art->to_json();
        }
        return j;
    }

    if (cap_id == "gisk.export_vector") {
        if (!input.contains("input_vector")) {
            return make_error(ErrorCode::InvalidArgument, "Missing 'input_vector'");
        }
        auto in_p = artifacts_.resolve_input(input["input_vector"].get<std::string>(), config_.allowed_roots);
        if (!in_p) return std::unexpected(in_p.error());

        ops::ExportVectorOptions opts;
        opts.output_driver = input.value("output_driver", "GPKG");
        opts.layer_name = input.value("layer_name", "");

        std::filesystem::path out_p;
        if (input.contains("output_vector") && !input["output_vector"].get<std::string>().empty()) {
            out_p = input["output_vector"].get<std::string>();
            if (!core::is_path_within_roots(out_p, config_.allowed_roots)) {
                return make_error(ErrorCode::PathTraversalDenied, "output_vector outside allowed_roots");
            }
        } else {
            const std::string ext = (opts.output_driver == "GeoJSON") ? ".geojson"
                                  : (opts.output_driver == "ESRI Shapefile") ? ".shp"
                                  : ".gpkg";
            out_p = artifacts_.allocate_output_path("export" + ext);
        }

        auto res = ops::export_vector(*in_p, out_p, opts);
        if (!res) return std::unexpected(res.error());

        nlohmann::json j = res->to_json();
        if (auto art = artifacts_.register_local(out_p, "exported_vector", opts.output_driver, config_.allowed_roots)) {
            j["output_artifact"] = art->to_json();
        }
        return j;
    }

    if (cap_id == "gisk.raster_diff") {
        if (!input.contains("raster_a") || !input.contains("raster_b")) {
            return make_error(ErrorCode::InvalidArgument, "Missing 'raster_a' or 'raster_b'");
        }
        auto ra = artifacts_.resolve_input(input["raster_a"].get<std::string>(), config_.allowed_roots);
        if (!ra) return std::unexpected(ra.error());
        auto rb = artifacts_.resolve_input(input["raster_b"].get<std::string>(), config_.allowed_roots);
        if (!rb) return std::unexpected(rb.error());

        std::filesystem::path out_p;
        if (input.contains("output_raster") && !input["output_raster"].get<std::string>().empty()) {
            out_p = input["output_raster"].get<std::string>();
            if (!core::is_path_within_roots(out_p, config_.allowed_roots)) {
                return make_error(ErrorCode::PathTraversalDenied, "output_raster outside allowed_roots");
            }
        } else {
            out_p = artifacts_.allocate_output_path("raster_diff.tif");
        }

        ops::RasterDiffOptions opts;
        opts.band_a = input.value("band_a", 1);
        opts.band_b = input.value("band_b", 1);
        if (input.contains("clamp_min") && !input["clamp_min"].is_null()) {
            opts.clamp_min = input["clamp_min"].get<double>();
        }
        opts.max_pixels = config_.max_pixels;
        opts.stop_token = st;

        auto res = ops::raster_diff(*ra, *rb, out_p, opts);
        if (!res) return std::unexpected(res.error());
        nlohmann::json j = res->to_json();
        if (auto art = artifacts_.register_local(out_p, "raster_diff", "GeoTIFF", config_.allowed_roots)) {
            j["output_artifact"] = art->to_json();
        }
        return j;
    }

    if (cap_id == "gisk.zonal_stats") {
        if (!input.contains("input_vector") || !input.contains("value_raster")) {
            return make_error(ErrorCode::InvalidArgument, "Missing 'input_vector' or 'value_raster'");
        }
        auto iv = artifacts_.resolve_input(input["input_vector"].get<std::string>(), config_.allowed_roots);
        if (!iv) return std::unexpected(iv.error());
        auto vr = artifacts_.resolve_input(input["value_raster"].get<std::string>(), config_.allowed_roots);
        if (!vr) return std::unexpected(vr.error());

        std::filesystem::path out_p;
        if (input.contains("output_vector") && !input["output_vector"].get<std::string>().empty()) {
            out_p = input["output_vector"].get<std::string>();
            if (!core::is_path_within_roots(out_p, config_.allowed_roots)) {
                return make_error(ErrorCode::PathTraversalDenied, "output_vector outside allowed_roots");
            }
        } else {
            out_p = artifacts_.allocate_output_path("zonal_stats.gpkg");
        }

        ops::ZonalStatsOptions opts;
        opts.band_index = input.value("band_index", 1);
        opts.field_prefix = input.value("field_prefix", "val");
        opts.compute_shape_index = input.value("compute_shape_index", true);
        opts.stop_token = st;

        auto res = ops::zonal_stats(*iv, *vr, out_p, opts);
        if (!res) return std::unexpected(res.error());
        nlohmann::json j = res->to_json();
        if (auto art = artifacts_.register_local(out_p, "zonal_stats", "GPKG", config_.allowed_roots)) {
            j["output_artifact"] = art->to_json();
        }
        return j;
    }

    return make_error(ErrorCode::InvalidArgument,
                      std::format("Unknown capability: {}", cap_id));
}

Result<void> HttpServer::run(std::stop_token stop_token) {
    const int srv_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (srv_fd < 0) {
        return make_error(ErrorCode::IoError, "Failed to create server socket");
    }

    int opt = 1;
    ::setsockopt(srv_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config_.port);
    if (::inet_pton(AF_INET, config_.host.c_str(), &addr.sin_addr) != 1) {
        ::close(srv_fd);
        return make_error(ErrorCode::InvalidArgument,
                          std::format("Invalid bind host: {}", config_.host));
    }

    if (::bind(srv_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(srv_fd);
        return make_error(ErrorCode::IoError,
                          std::format("Failed to bind {}:{}", config_.host, config_.port));
    }

    if (::listen(srv_fd, 64) < 0) {
        ::close(srv_fd);
        return make_error(ErrorCode::IoError, "Failed to listen on server socket");
    }

    std::vector<std::jthread> client_threads;
    while (!stop_token.stop_requested()) {
        pollfd pfd{srv_fd, POLLIN, 0};
        const int pr = ::poll(&pfd, 1, 250);
        if (pr <= 0) {
            continue;
        }
        if ((pfd.revents & POLLIN) != 0) {
            const int cfd = ::accept(srv_fd, nullptr, nullptr);
            if (cfd >= 0) {
                if (client_threads.size() > 64) {
                    client_threads.clear();
                }
                client_threads.emplace_back([this, cfd]() { handle_client(cfd); });
            }
        }
    }

    ::close(srv_fd);
    return {};
}

void HttpServer::handle_client(int client_fd) {
    timeval tv{60, 0};
    ::setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    auto send_resp = [&](const HttpResponse& resp) {
        const std::string header = std::format(
            "HTTP/1.1 {} {}\r\n"
            "Content-Type: {}\r\n"
            "Content-Length: {}\r\n"
            "Connection: close\r\n"
            "X-Content-Type-Options: nosniff\r\n"
            "{}"
            "\r\n",
            resp.status, status_text(resp.status),
            resp.content_type,
            resp.body.size(),
            resp.extra_headers);
        send_all(client_fd, header);
        if (!resp.body.empty()) {
            send_all(client_fd, resp.body);
        }
    };

    HttpRequest req;
    int parse_err = 0;
    if (!read_http_request(client_fd, req, parse_err)) {
        if (parse_err != 0) {
            send_resp(json_response(parse_err, {{"error", "BAD_REQUEST"}}));
        }
        ::close(client_fd);
        return;
    }

    // Public liveness and readiness endpoints (§5.2)
    if (req.method == "GET" && (req.path == "/health" || req.path == "/api/v1/health")) {
        send_resp(json_response(200, {
            {"status", "ok"},
            {"service", "GIS-K"},
            {"version", kVersion},
        }));
        ::close(client_fd);
        return;
    }
    if (req.method == "GET" && req.path == "/ready") {
        send_resp(json_response(200, {
            {"status", "ready"},
            {"service", "GIS-K"},
            {"version", kVersion},
            {"gdal_version", gdal_version()},
            {"capabilities_count", core::CapabilityCatalog::all().size()},
        }));
        ::close(client_fd);
        return;
    }

    // Authenticate all other endpoints
    std::string presented_token;
    if (auto it = req.headers.find("authorization"); it != req.headers.end()) {
        constexpr std::string_view prefix = "Bearer ";
        if (it->second.starts_with(prefix)) {
            presented_token = it->second.substr(prefix.size());
        }
    } else if (auto it2 = req.headers.find("x-gisk-token"); it2 != req.headers.end()) {
        presented_token = it2->second;
    }

    if (presented_token.empty() || !constant_time_equal(presented_token, config_.api_token)) {
        send_resp(json_response(401, {
            {"error", "UNAUTHORIZED"},
            {"message", "Missing or invalid Bearer token"},
        }));
        ::close(client_fd);
        return;
    }

    auto parse_json_body = [&]() -> Result<nlohmann::json> {
        try {
            return nlohmann::json::parse(req.body.empty() ? "{}" : req.body);
        } catch (const std::exception& e) {
            return make_error(ErrorCode::InvalidArgument,
                              std::format("Invalid JSON body: {}", e.what()));
        }
    };

    HttpResponse resp = json_response(404, {{"error", "NOT_FOUND"}});

    if (req.method == "GET" && req.path == "/v1/info") {
        resp = json_response(200, {
            {"service", "GIS-K"},
            {"version", kVersion},
            {"constitution_id", kConstitutionId},
            {"gdal_version", gdal_version()},
        });
    } else if (req.method == "GET" && req.path == "/v1/openapi.json") {
        resp = json_response(200, build_openapi_spec());
    } else if (req.method == "GET" && (req.path == "/v1/capabilities" || req.path == "/api/v1/catalog")) {
        resp = json_response(200, core::CapabilityCatalog::to_json());
    } else if (req.method == "GET" && req.path.starts_with("/v1/capabilities/")) {
        const std::string cap_id = req.path.substr(std::string_view("/v1/capabilities/").size());
        if (auto found = core::CapabilityCatalog::find(cap_id)) {
            resp = json_response(200, found->to_json());
        } else {
            resp = json_response(404, {{"error", "CAPABILITY_NOT_FOUND"}});
        }
    } else if (req.method == "POST" && req.path == "/v1/artifacts") {
        auto body = parse_json_body();
        if (!body) {
            resp = error_response(body.error());
        } else if (body->contains("path")) {
            auto rec = artifacts_.register_local(
                (*body)["path"].get<std::string>(),
                body->value("role", "dataset"),
                body->value("format", ""),
                config_.allowed_roots);
            resp = rec ? json_response(201, rec->to_json()) : error_response(rec.error());
        } else if (body->contains("filename") && body->contains("content_base64")) {
            auto bytes = base64_decode((*body)["content_base64"].get<std::string>());
            if (!bytes) {
                resp = error_response(Error{ErrorCode::InvalidArgument, "Invalid base64 payload"});
            } else {
                auto rec = artifacts_.store_uploaded(
                    (*body)["filename"].get<std::string>(),
                    *bytes,
                    body->value("role", "uploaded"));
                resp = rec ? json_response(201, rec->to_json()) : error_response(rec.error());
            }
        } else {
            resp = error_response(Error{ErrorCode::InvalidArgument, "Provide 'path' or ('filename' + 'content_base64')"});
        }
    } else if (req.method == "GET" && req.path == "/v1/artifacts") {
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& a : artifacts_.list()) {
            arr.push_back(a.to_json());
        }
        resp = json_response(200, {{"artifacts", std::move(arr)}});
    } else if (req.method == "GET" && req.path.starts_with("/v1/artifacts/") && req.path.ends_with("/download")) {
        constexpr std::string_view prefix = "/v1/artifacts/";
        constexpr std::string_view suffix = "/download";
        const std::string aid = req.path.substr(prefix.size(), req.path.size() - prefix.size() - suffix.size());
        auto rec = artifacts_.get(aid);
        if (!rec) {
            resp = json_response(404, {{"error", "ARTIFACT_NOT_FOUND"}});
        } else {
            std::filesystem::path target_file = rec->path;
            const auto qp = parse_query(req.query);
            if (auto it = qp.find("sidecar"); it != qp.end() && !it->second.empty()) {
                bool matched = false;
                for (const auto& sc : rec->sidecar_files) {
                    if (std::filesystem::path(sc).extension() == it->second) {
                        target_file = sc;
                        matched = true;
                        break;
                    }
                }
                if (!matched) {
                    resp = json_response(404, {{"error", "SIDECAR_NOT_FOUND"}});
                    send_resp(resp);
                    ::close(client_fd);
                    return;
                }
            }
            std::ifstream f(target_file, std::ios::binary);
            if (!f.is_open()) {
                resp = error_response(Error{ErrorCode::IoError, "Cannot open artifact file"});
            } else {
                std::ostringstream ss;
                ss << f.rdbuf();
                resp = HttpResponse{
                    .status = 200,
                    .content_type = "application/octet-stream",
                    .body = ss.str(),
                    .extra_headers = std::format(
                        "Content-Disposition: attachment; filename=\"{}\"\r\n",
                        target_file.filename().string()),
                };
            }
        }
    } else if (req.method == "GET" && req.path.starts_with("/v1/artifacts/")) {
        const std::string aid = req.path.substr(std::string_view("/v1/artifacts/").size());
        if (auto rec = artifacts_.get(aid)) {
            resp = json_response(200, rec->to_json());
        } else {
            resp = json_response(404, {{"error", "ARTIFACT_NOT_FOUND"}});
        }
    } else if (req.method == "POST" && req.path == "/v1/jobs") {
        auto body = parse_json_body();
        if (!body) {
            resp = error_response(body.error());
        } else if (!body->contains("capability")) {
            resp = error_response(Error{ErrorCode::InvalidArgument, "Missing 'capability'"});
        } else {
            const std::string cap_id = (*body)["capability"].get<std::string>();
            const nlohmann::json input = body->value("input", nlohmann::json::object());
            const bool is_async = body->value("async", true);

            if (is_async) {
                auto jid = jobs_.submit(cap_id, [this, cap_id, input](std::stop_token st) {
                    return execute_capability(cap_id, input, st);
                });
                if (!jid) {
                    resp = error_response(jid.error());
                } else {
                    auto rec = jobs_.get(*jid);
                    resp = json_response(202, rec ? rec->to_json() : nlohmann::json{{"id", *jid}, {"state", "QUEUED"}});
                }
            } else {
                auto jid = jobs_.submit(cap_id, [this, cap_id, input](std::stop_token st) {
                    return execute_capability(cap_id, input, st);
                });
                if (!jid) {
                    resp = error_response(jid.error());
                } else {
                    // Wait synchronously for completion
                    while (true) {
                        auto rec = jobs_.get(*jid);
                        if (rec && (rec->state == JobState::Succeeded ||
                                    rec->state == JobState::Failed ||
                                    rec->state == JobState::Cancelled)) {
                            resp = (rec->state == JobState::Succeeded)
                                ? json_response(200, rec->to_json())
                                : json_response(422, rec->to_json());
                            break;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(15));
                    }
                }
            }
        }
    } else if (req.method == "GET" && (req.path == "/v1/jobs" || req.path == "/api/v1/jobs")) {
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& j : jobs_.list()) {
            arr.push_back(j.to_json());
        }
        resp = json_response(200, {{"jobs", std::move(arr)}});
    } else if (req.method == "GET" && req.path.starts_with("/v1/jobs/") && req.path.ends_with("/results")) {
        constexpr std::string_view prefix = "/v1/jobs/";
        constexpr std::string_view suffix = "/results";
        const std::string jid = req.path.substr(prefix.size(), req.path.size() - prefix.size() - suffix.size());
        if (auto job = jobs_.get(jid)) {
            resp = json_response(200, {
                {"job_id", job->id},
                {"state", to_string(job->state)},
                {"result", job->result},
            });
        } else {
            resp = json_response(404, {{"error", "JOB_NOT_FOUND"}});
        }
    } else if (req.method == "GET" && req.path.starts_with("/v1/jobs/") && req.path.ends_with("/manifest")) {
        constexpr std::string_view prefix = "/v1/jobs/";
        constexpr std::string_view suffix = "/manifest";
        const std::string jid = req.path.substr(prefix.size(), req.path.size() - prefix.size() - suffix.size());
        if (auto job = jobs_.get(jid)) {
            nlohmann::json manifest = job->result.contains("manifest") ? job->result["manifest"] : job->result;
            resp = json_response(200, {
                {"job_id", job->id},
                {"state", to_string(job->state)},
                {"manifest", std::move(manifest)},
            });
        } else {
            resp = json_response(404, {{"error", "JOB_NOT_FOUND"}});
        }
    } else if (req.method == "POST" && req.path.starts_with("/v1/jobs/") && req.path.ends_with("/cancel")) {
        constexpr std::string_view prefix = "/v1/jobs/";
        constexpr std::string_view suffix = "/cancel";
        const std::string jid = req.path.substr(prefix.size(), req.path.size() - prefix.size() - suffix.size());
        if (jobs_.cancel(jid)) {
            resp = json_response(200, {{"job_id", jid}, {"cancel_requested", true}});
        } else {
            resp = json_response(404, {{"error", "JOB_NOT_FOUND_OR_TERMINAL"}});
        }
    } else if (req.method == "GET" && req.path.starts_with("/v1/jobs/")) {
        const std::string jid = req.path.substr(std::string_view("/v1/jobs/").size());
        if (auto job = jobs_.get(jid)) {
            resp = json_response(200, job->to_json());
        } else {
            resp = json_response(404, {{"error", "JOB_NOT_FOUND"}});
        }
    } else if (req.method == "POST" && req.path == "/mcp") {
        // Streamable HTTP MCP transport (JSON-RPC 2.0)
        auto body = parse_json_body();
        if (!body) {
            resp = error_response(body.error());
        } else if (auto mcp_resp = mcp_.handle_request(*body)) {
            resp = json_response(200, *mcp_resp);
        } else {
            resp = HttpResponse{202, "application/json", "", ""};
        }
    } else if (req.method == "GET" && req.path == "/v1/preview/raster") {
        const auto params = parse_query(req.query);
        if (auto it = params.find("path"); it == params.end() || it->second.empty()) {
            resp = error_response(Error{ErrorCode::InvalidArgument, "Missing 'path' query parameter"});
        } else {
            auto resolved = artifacts_.resolve_input(it->second, config_.allowed_roots);
            if (!resolved) {
                resp = error_response(resolved.error());
            } else {
                int max_dim = 1200;
                if (auto it_dim = params.find("max_dim"); it_dim != params.end()) {
                    try { max_dim = std::stoi(it_dim->second); } catch (...) {}
                }
                auto res = render_raster_preview(*resolved, max_dim, {});
                resp = res ? json_response(200, *res) : error_response(res.error());
            }
        }
    }

    send_resp(resp);
    ::close(client_fd);
}

} // namespace gisk::server
