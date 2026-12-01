#pragma once

#include "gisk/core/error.hpp"

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace gisk::server {

struct ArtifactRecord {
    std::string id;
    std::string role;
    std::string format;
    std::string path;
    std::string sha256;
    std::uint64_t size_bytes = 0;
    std::string created_at_utc;
    std::vector<std::string> sidecar_files;
    nlohmann::json metadata;

    [[nodiscard]] nlohmann::json to_json() const;
};

/// Persistent SQLite-backed artifact registry supporting both local authorized files
/// and remote uploads/downloads (GIS-K-DEV-002 v0.2.0 §7).
class ArtifactStore {
public:
    explicit ArtifactStore(std::filesystem::path state_dir);
    ~ArtifactStore();

    ArtifactStore(const ArtifactStore&) = delete;
    ArtifactStore& operator=(const ArtifactStore&) = delete;

    [[nodiscard]] Result<void> init();

    [[nodiscard]] Result<ArtifactRecord> register_local(
        const std::filesystem::path& path,
        const std::string& role = "dataset",
        const std::string& format_hint = "",
        std::span<const std::filesystem::path> allowed_roots = {},
        const nlohmann::json& metadata = nlohmann::json::object());

    [[nodiscard]] Result<ArtifactRecord> store_uploaded(
        const std::string& filename,
        std::span<const std::byte> data,
        const std::string& role = "uploaded");

    [[nodiscard]] std::optional<ArtifactRecord> get(const std::string& id) const;
    [[nodiscard]] std::vector<ArtifactRecord> list() const;

    /// Resolves either an artifact ID ("art_...") or an authorized local path.
    [[nodiscard]] Result<std::filesystem::path> resolve_input(
        const std::string& id_or_path,
        std::span<const std::filesystem::path> allowed_roots) const;

    /// Allocates a safe output path inside the managed artifacts directory.
    [[nodiscard]] std::filesystem::path allocate_output_path(const std::string& filename) const;

    [[nodiscard]] const std::filesystem::path& state_dir() const noexcept { return state_dir_; }

private:
    Result<void> persist(const ArtifactRecord& rec);

    std::filesystem::path state_dir_;
    std::filesystem::path files_dir_;
    mutable std::mutex mutex_;
    sqlite3* db_ = nullptr;
};

} // namespace gisk::server
