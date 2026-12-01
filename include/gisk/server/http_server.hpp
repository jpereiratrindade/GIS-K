#pragma once

#include "gisk/core/error.hpp"
#include "gisk/server/artifact_store.hpp"
#include "gisk/server/job_manager.hpp"
#include "gisk/server/mcp_server.hpp"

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
    std::filesystem::path state_dir = "/tmp/gisk_state";
    std::size_t worker_threads = 2;
    std::uint64_t max_pixels = 1'000'000'000ULL;
};

/// Lightweight, bounded HTTP/1.1 REST + Streamable HTTP MCP server exposing GIS-K core operations.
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
    [[nodiscard]] Result<nlohmann::json> execute_capability(
        const std::string& cap_id,
        const nlohmann::json& input,
        std::stop_token st);

    HttpServerConfig config_;
    ArtifactStore artifacts_;
    JobManager jobs_;
    McpServer mcp_;
};

} // namespace gisk::server
