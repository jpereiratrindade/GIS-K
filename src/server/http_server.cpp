#include "gisk/server/http_server.hpp"
#include "gisk/core/catalog.hpp"
#include "gisk/core/integrity.hpp"
#include "gisk/core/provenance.hpp"
#include "gisk/ops/classify.hpp"
#include "gisk/ops/geometry.hpp"
#include "gisk/ops/inspect.hpp"
#include "gisk/ops/polygonize.hpp"
#include "gisk/server/preview.hpp"
#include "gisk/version.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/crypto.h>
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
#include <print>
#include <sstream>
#include <string>
#include <string_view>

namespace gisk::server {

namespace {

constexpr std::size_t kMaxRequestBytes = 4 * 1024 * 1024; // 4 MiB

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

std::string status_text(int code) {
    switch (code) {
        case 200: return "OK";
        case 202: return "Accepted";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 413: return "Payload Too Large";
        case 422: return "Unprocessable Entity";
        case 500: return "Internal Server Error";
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
    std::array<char, 4096> chunk{};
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

} // namespace

HttpServer::HttpServer(HttpServerConfig config)
    : config_(std::move(config)),
      jobs_(config_.worker_threads) {
    if (config_.api_token.empty()) {
        config_.api_token = generate_token();
    }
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
                // Reap finished threads periodically
                std::erase_if(client_threads, [](const std::jthread&) { return false; });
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
    timeval tv{30, 0};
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

    // Public liveness endpoint
    if (req.method == "GET" && req.path == "/api/v1/health") {
        send_resp(json_response(200, {
            {"status", "ok"},
            {"service", "GIS-K"},
            {"version", kVersion},
            {"gdal_version", gdal_version()},
            {"constitution_id", kConstitutionId},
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

    auto check_path_allowed = [&](const std::filesystem::path& p) -> Result<void> {
        if (!core::is_path_within_roots(p, config_.allowed_roots)) {
            return make_error(ErrorCode::PathTraversalDenied,
                              std::format("Path '{}' is outside authorized roots", p.string()));
        }
        return {};
    };

    auto parse_json_body = [&]() -> Result<nlohmann::json> {
        try {
            return nlohmann::json::parse(req.body.empty() ? "{}" : req.body);
        } catch (const std::exception& e) {
            return make_error(ErrorCode::InvalidArgument,
                              std::format("Invalid JSON body: {}", e.what()));
        }
    };

    HttpResponse resp = json_response(404, {{"error", "NOT_FOUND"}});

    if (req.method == "GET" && req.path == "/api/v1/catalog") {
        resp = json_response(200, core::CapabilityCatalog::to_json());
    } else if (req.method == "POST" && req.path == "/api/v1/inspect/raster") {
        auto body = parse_json_body();
        if (!body) {
            resp = error_response(body.error());
        } else if (!body->contains("path")) {
            resp = error_response(Error{ErrorCode::InvalidArgument, "Missing 'path'"});
        } else {
            const std::filesystem::path p = (*body)["path"].get<std::string>();
            if (auto chk = check_path_allowed(p); !chk) {
                resp = error_response(chk.error());
            } else {
                ops::InspectOptions opts;
                opts.compute_statistics = body->value("compute_statistics", false);
                auto res = ops::inspect_raster(p, opts);
                resp = res ? json_response(200, res->to_json()) : error_response(res.error());
            }
        }
    } else if (req.method == "POST" && req.path == "/api/v1/inspect/vector") {
        auto body = parse_json_body();
        if (!body) {
            resp = error_response(body.error());
        } else if (!body->contains("path")) {
            resp = error_response(Error{ErrorCode::InvalidArgument, "Missing 'path'"});
        } else {
            const std::filesystem::path p = (*body)["path"].get<std::string>();
            if (auto chk = check_path_allowed(p); !chk) {
                resp = error_response(chk.error());
            } else {
                auto res = ops::inspect_vector(p);
                resp = res ? json_response(200, res->to_json()) : error_response(res.error());
            }
        }
    } else if (req.method == "POST" && req.path == "/api/v1/validate-geometry") {
        auto body = parse_json_body();
        if (!body) {
            resp = error_response(body.error());
        } else if (!body->contains("path")) {
            resp = error_response(Error{ErrorCode::InvalidArgument, "Missing 'path'"});
        } else {
            const std::filesystem::path p = (*body)["path"].get<std::string>();
            if (auto chk = check_path_allowed(p); !chk) {
                resp = error_response(chk.error());
            } else {
                auto res = ops::validate_geometry(p, body->value("layer_name", ""));
                resp = res ? json_response(200, res->to_json()) : error_response(res.error());
            }
        }
    } else if (req.method == "POST" && req.path == "/api/v1/measure") {
        auto body = parse_json_body();
        if (!body) {
            resp = error_response(body.error());
        } else if (!body->contains("path")) {
            resp = error_response(Error{ErrorCode::InvalidArgument, "Missing 'path'"});
        } else {
            const std::filesystem::path p = (*body)["path"].get<std::string>();
            if (auto chk = check_path_allowed(p); !chk) {
                resp = error_response(chk.error());
            } else {
                auto res = ops::measure_vector_layer(p, body->value("layer_name", ""));
                resp = res ? json_response(200, res->to_json()) : error_response(res.error());
            }
        }
    } else if (req.method == "POST" && req.path == "/api/v1/classify") {
        auto body = parse_json_body();
        if (!body) {
            resp = error_response(body.error());
        } else if (!body->contains("input_raster") || !body->contains("output_mask")) {
            resp = error_response(Error{ErrorCode::InvalidArgument, "Missing 'input_raster' or 'output_mask'"});
        } else {
            const std::filesystem::path in_p = (*body)["input_raster"].get<std::string>();
            const std::filesystem::path out_p = (*body)["output_mask"].get<std::string>();
            auto c1 = check_path_allowed(in_p);
            auto c2 = check_path_allowed(out_p);
            if (!c1) {
                resp = error_response(c1.error());
            } else if (!c2) {
                resp = error_response(c2.error());
            } else {
                ops::ClassifyOptions opts;
                const std::string m = body->value("method", "arboreal_exg");
                opts.method = (m == "unsupervised_kmeans")
                    ? ops::ClassifyMethod::UnsupervisedKMeans
                    : ops::ClassifyMethod::ArborealExG;
                opts.exg_threshold = body->value("exg_threshold", 0.08);
                opts.ngrdi_threshold = body->value("ngrdi_threshold", 0.0);
                opts.min_luma = body->value("min_luma", 15.0);
                opts.morph_radius = body->value("morph_radius", 1);
                opts.clusters = body->value("clusters", 3);
                opts.seed = body->value("seed", 42ULL);
                opts.max_pixels = config_.max_pixels;

                if (body->value("async", false)) {
                    auto job_id = jobs_.submit("classify_raster", [in_p, out_p, opts](std::stop_token st) mutable -> Result<nlohmann::json> {
                        opts.stop_token = st;
                        auto r = ops::classify_raster(in_p, out_p, opts);
                        if (!r) return std::unexpected(r.error());
                        return r->to_json();
                    });
                    resp = job_id
                        ? json_response(202, {{"job_id", *job_id}, {"state", "queued"}})
                        : error_response(job_id.error());
                } else {
                    auto res = ops::classify_raster(in_p, out_p, opts);
                    resp = res ? json_response(200, res->to_json()) : error_response(res.error());
                }
            }
        }
    } else if (req.method == "POST" && req.path == "/api/v1/polygonize") {
        auto body = parse_json_body();
        if (!body) {
            resp = error_response(body.error());
        } else if (!body->contains("input_raster") || !body->contains("output_vector")) {
            resp = error_response(Error{ErrorCode::InvalidArgument, "Missing 'input_raster' or 'output_vector'"});
        } else {
            const std::filesystem::path in_p = (*body)["input_raster"].get<std::string>();
            const std::filesystem::path out_p = (*body)["output_vector"].get<std::string>();
            auto c1 = check_path_allowed(in_p);
            auto c2 = check_path_allowed(out_p);
            std::optional<std::filesystem::path> ortho_p;
            if (body->contains("reference_orthophoto") && !(*body)["reference_orthophoto"].is_null()) {
                const std::string op = (*body)["reference_orthophoto"].get<std::string>();
                if (!op.empty()) {
                    ortho_p = op;
                    if (auto c3 = check_path_allowed(*ortho_p); !c3) {
                        resp = error_response(c3.error());
                        send_resp(resp);
                        ::close(client_fd);
                        return;
                    }
                }
            }
            if (!c1) {
                resp = error_response(c1.error());
            } else if (!c2) {
                resp = error_response(c2.error());
            } else {
                ops::PolygonizeOptions opts;
                opts.band_index = body->value("band_index", 1);
                opts.connectedness_8 = body->value("connectedness_8", false);
                opts.exclude_zero = body->value("exclude_zero", true);
                opts.output_driver = body->value("output_driver", "GPKG");
                opts.validate_and_fix = body->value("validate_and_fix", true);
                opts.compute_metrics = body->value("compute_metrics", true);
                opts.reference_orthophoto = ortho_p;
                opts.max_pixels = config_.max_pixels;
                if (body->contains("class_labels") && (*body)["class_labels"].is_object()) {
                    for (const auto& [k, v] : (*body)["class_labels"].items()) {
                        try {
                            opts.class_labels.emplace(std::stoll(k), v.get<std::string>());
                        } catch (...) {}
                    }
                }

                if (body->value("async", false)) {
                    auto job_id = jobs_.submit("polygonize", [in_p, out_p, opts](std::stop_token) -> Result<nlohmann::json> {
                        auto r = ops::polygonize(in_p, out_p, opts);
                        if (!r) return std::unexpected(r.error());
                        return r->to_json();
                    });
                    resp = job_id
                        ? json_response(202, {{"job_id", *job_id}, {"state", "queued"}})
                        : error_response(job_id.error());
                } else {
                    auto res = ops::polygonize(in_p, out_p, opts);
                    resp = res ? json_response(200, res->to_json()) : error_response(res.error());
                }
            }
        }
    } else if (req.method == "POST" && req.path == "/api/v1/export-vector") {
        auto body = parse_json_body();
        if (!body) {
            resp = error_response(body.error());
        } else if (!body->contains("input_vector") || !body->contains("output_vector")) {
            resp = error_response(Error{ErrorCode::InvalidArgument, "Missing 'input_vector' or 'output_vector'"});
        } else {
            const std::filesystem::path in_p = (*body)["input_vector"].get<std::string>();
            const std::filesystem::path out_p = (*body)["output_vector"].get<std::string>();
            auto c1 = check_path_allowed(in_p);
            auto c2 = check_path_allowed(out_p);
            if (!c1) {
                resp = error_response(c1.error());
            } else if (!c2) {
                resp = error_response(c2.error());
            } else {
                ops::ExportVectorOptions opts;
                opts.output_driver = body->value("output_driver", "GPKG");
                opts.layer_name = body->value("layer_name", "");
                auto res = ops::export_vector(in_p, out_p, opts);
                resp = res ? json_response(200, res->to_json()) : error_response(res.error());
            }
        }
    } else if (req.method == "GET" && req.path == "/api/v1/jobs") {
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& j : jobs_.list()) {
            arr.push_back(j.to_json());
        }
        resp = json_response(200, {{"jobs", std::move(arr)}});
    } else if (req.method == "GET" && req.path.starts_with("/api/v1/jobs/")) {
        const std::string job_id = req.path.substr(std::string_view("/api/v1/jobs/").size());
        if (auto job = jobs_.get(job_id)) {
            resp = json_response(200, job->to_json());
        } else {
            resp = json_response(404, {{"error", "JOB_NOT_FOUND"}});
        }
    } else if (req.method == "POST" && req.path.starts_with("/api/v1/jobs/") && req.path.ends_with("/cancel")) {
        constexpr std::string_view prefix = "/api/v1/jobs/";
        constexpr std::string_view suffix = "/cancel";
        const std::string job_id = req.path.substr(prefix.size(), req.path.size() - prefix.size() - suffix.size());
        if (jobs_.cancel(job_id)) {
            resp = json_response(200, {{"job_id", job_id}, {"cancel_requested", true}});
        } else {
            resp = json_response(404, {{"error", "JOB_NOT_FOUND_OR_TERMINAL"}});
        }
    } else if (req.method == "GET" && req.path == "/api/v1/preview/raster") {
        const auto params = parse_query(req.query);
        if (auto it = params.find("path"); it == params.end() || it->second.empty()) {
            resp = error_response(Error{ErrorCode::InvalidArgument, "Missing 'path' query parameter"});
        } else {
            int max_dim = 1200;
            if (auto it_dim = params.find("max_dim"); it_dim != params.end()) {
                try {
                    max_dim = std::stoi(it_dim->second);
                } catch (...) {}
            }
            auto res = render_raster_preview(it->second, max_dim, config_.allowed_roots);
            resp = res ? json_response(200, *res) : error_response(res.error());
        }
    } else if (req.method == "GET" && req.path == "/api/v1/artifacts/download") {
        const auto params = parse_query(req.query);
        if (auto it = params.find("path"); it == params.end() || it->second.empty()) {
            resp = error_response(Error{ErrorCode::InvalidArgument, "Missing 'path' query parameter"});
        } else {
            auto valid = core::validate_input_path(it->second);
            if (!valid) {
                resp = error_response(valid.error());
            } else if (auto chk = check_path_allowed(*valid); !chk) {
                resp = error_response(chk.error());
            } else {
                std::ifstream f(*valid, std::ios::binary);
                if (!f.is_open()) {
                    resp = error_response(Error{ErrorCode::IoError, "Cannot open artifact"});
                } else {
                    std::ostringstream ss;
                    ss << f.rdbuf();
                    resp = HttpResponse{
                        .status = 200,
                        .content_type = "application/octet-stream",
                        .body = ss.str(),
                        .extra_headers = std::format(
                            "Content-Disposition: attachment; filename=\"{}\"\r\n",
                            valid->filename().string()),
                    };
                }
            }
        }
    }

    send_resp(resp);
    ::close(client_fd);
}

} // namespace gisk::server
