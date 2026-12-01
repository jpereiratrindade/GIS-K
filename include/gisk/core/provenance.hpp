#pragma once

#include "gisk/core/error.hpp"
#include "gisk/core/spatial_ref.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <flat_map>
#include <string>
#include <vector>

namespace gisk::core {

struct ArtifactRef {
    std::string role; // e.g. "input_mask", "output_vector"
    std::string path;
    std::string sha256;
    std::uint64_t size_bytes = 0;
};

/// Auditable execution manifest (GIS-K-CONST-001 §8 & §9.4).
struct ExecutionManifest {
    std::string operation;
    std::string gisk_version;
    std::string gdal_version;
    std::string timestamp_utc;
    double duration_ms = 0.0;
    bool success = false;

    std::vector<ArtifactRef> inputs;
    std::vector<ArtifactRef> outputs;
    std::flat_map<std::string, std::string> parameters;
    std::vector<std::string> warnings;
    std::vector<std::string> epistemic_notes;
    std::string error_message;

    [[nodiscard]] nlohmann::json to_json() const;
    [[nodiscard]] Result<void> write_json(const std::filesystem::path& path) const;
};

/// Returns current UTC timestamp formatted as ISO-8601 (e.g. "2026-12-01T18:40:00Z").
[[nodiscard]] std::string current_utc_iso8601();

/// Builds an ArtifactRef by computing SHA-256 and file size of an existing file.
[[nodiscard]] Result<ArtifactRef> make_artifact_ref(std::string role,
                                                    const std::filesystem::path& path);

} // namespace gisk::core
