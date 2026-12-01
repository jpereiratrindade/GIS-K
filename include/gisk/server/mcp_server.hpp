#pragma once

#include "gisk/server/job_manager.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <istream>
#include <ostream>
#include <vector>

namespace gisk::server {

struct McpServerConfig {
    std::vector<std::filesystem::path> allowed_roots;
    std::uint64_t max_pixels = 1'000'000'000ULL;
};

/// JSON-RPC 2.0 MCP Server over stdio sharing the exact same GIS-K core operations.
class McpServer {
public:
    explicit McpServer(McpServerConfig config = {});

    /// Processes a single JSON-RPC 2.0 request object and returns a response (or nullopt for notifications).
    [[nodiscard]] std::optional<nlohmann::json> handle_request(const nlohmann::json& req);

    /// Runs the stdio line-delimited JSON-RPC 2.0 loop until EOF.
    int run_stdio(std::istream& in, std::ostream& out);

private:
    nlohmann::json list_tools() const;
    nlohmann::json call_tool(const std::string& name, const nlohmann::json& args);

    McpServerConfig config_;
    JobManager jobs_;
};

} // namespace gisk::server
