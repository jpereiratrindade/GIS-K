#pragma once

#include "gisk/core/error.hpp"
#include "gisk/server/job_manager.hpp"

#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <vector>

namespace gisk::server {

struct HttpServerConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 8098;
    std::string api_token;
    std::vector<std::filesystem::path> allowed_roots;
    std::size_t worker_threads = 2;
    std::uint64_t max_pixels = 100'000'000ULL;
};

/// Lightweight, bounded HTTP/1.1 REST server exposing GIS-K core operations.
class HttpServer {
public:
    explicit HttpServer(HttpServerConfig config);
    ~HttpServer();

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    /// Generates a cryptographically random 32-byte hex token using OpenSSL RAND_bytes.
    [[nodiscard]] static std::string generate_token();

    /// Starts listening and blocks until `stop_token` is requested.
    [[nodiscard]] Result<void> run(std::stop_token stop_token);

    [[nodiscard]] const HttpServerConfig& config() const noexcept { return config_; }

private:
    void handle_client(int client_fd);

    HttpServerConfig config_;
    JobManager jobs_;
};

} // namespace gisk::server
