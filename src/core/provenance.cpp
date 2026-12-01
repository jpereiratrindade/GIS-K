#include "gisk/core/provenance.hpp"
#include "gisk/core/integrity.hpp"
#include "gisk/version.hpp"

#include <gdal_version.h>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>

namespace gisk {

std::string_view gdal_version() noexcept {
    return GDALVersionInfo("RELEASE_NAME");
}

} // namespace gisk

namespace gisk::core {

std::string current_utc_iso8601() {
    const auto now = std::chrono::floor<std::chrono::seconds>(
        std::chrono::system_clock::now());
    return std::format("{:%FT%TZ}", now);
}

Result<ArtifactRef> make_artifact_ref(std::string role,
                                      const std::filesystem::path& path) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
        return make_error(ErrorCode::IoError,
                          std::format("Cannot stat file '{}': {}", path.string(), ec.message()));
    }

    auto hash = sha256_file(path);
    if (!hash) {
        return std::unexpected(hash.error());
    }

    return ArtifactRef{
        .role = std::move(role),
        .path = path.string(),
        .sha256 = std::move(*hash),
        .size_bytes = size,
    };
}

nlohmann::json ExecutionManifest::to_json() const {
    nlohmann::json j;
    j["constitution_id"] = kConstitutionId;
    j["operation"] = operation;
    j["gisk_version"] = gisk_version;
    j["gdal_version"] = gdal_version;
    j["timestamp_utc"] = timestamp_utc;
    j["duration_ms"] = duration_ms;
    j["success"] = success;

    nlohmann::json in_arr = nlohmann::json::array();
    for (const auto& a : inputs) {
        in_arr.push_back({
            {"role", a.role},
            {"path", a.path},
            {"sha256", a.sha256},
            {"size_bytes", a.size_bytes},
        });
    }
    j["inputs"] = std::move(in_arr);

    nlohmann::json out_arr = nlohmann::json::array();
    for (const auto& a : outputs) {
        out_arr.push_back({
            {"role", a.role},
            {"path", a.path},
            {"sha256", a.sha256},
            {"size_bytes", a.size_bytes},
        });
    }
    j["outputs"] = std::move(out_arr);

    nlohmann::json params_obj = nlohmann::json::object();
    for (const auto& [k, v] : parameters) {
        params_obj[k] = v;
    }
    j["parameters"] = std::move(params_obj);
    j["warnings"] = warnings;
    j["epistemic_notes"] = epistemic_notes;
    if (!error_message.empty()) {
        j["error_message"] = error_message;
    }
    return j;
}

Result<void> ExecutionManifest::write_json(const std::filesystem::path& path) const {
    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open()) {
        return make_error(ErrorCode::IoError,
                          std::format("Cannot open manifest output path: {}", path.string()));
    }
    out << to_json().dump(2) << '\n';
    if (!out.good()) {
        return make_error(ErrorCode::IoError,
                          std::format("Failed writing manifest to: {}", path.string()));
    }
    return {};
}

} // namespace gisk::core
