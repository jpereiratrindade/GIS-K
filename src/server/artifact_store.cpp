#include "gisk/server/artifact_store.hpp"
#include "gisk/core/integrity.hpp"
#include "gisk/core/provenance.hpp"

#include <openssl/rand.h>

#include <array>
#include <format>
#include <fstream>

namespace gisk::server {

namespace {

std::string generate_artifact_id() {
    std::array<unsigned char, 8> bytes{};
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
        return "art_fallback";
    }
    std::string out = "art_";
    for (const unsigned char b : bytes) {
        std::format_to(std::back_inserter(out), "{:02x}", b);
    }
    return out;
}

std::string infer_format(const std::filesystem::path& p, const std::string& hint) {
    if (!hint.empty()) {
        return hint;
    }
    const auto ext = p.extension().string();
    if (ext == ".tif" || ext == ".tiff") return "GeoTIFF";
    if (ext == ".gpkg") return "GPKG";
    if (ext == ".shp") return "ESRI Shapefile";
    if (ext == ".geojson" || ext == ".json") return "GeoJSON";
    return "binary";
}

std::vector<std::string> discover_sidecars(const std::filesystem::path& p) {
    std::vector<std::string> sidecars;
    if (p.extension() == ".shp") {
        for (const char* ext : {".dbf", ".shx", ".prj", ".cpg"}) {
            auto sc = p;
            sc.replace_extension(ext);
            std::error_code ec;
            if (std::filesystem::is_regular_file(sc, ec)) {
                sidecars.push_back(sc.string());
            }
        }
    }
    return sidecars;
}

std::string sanitize_filename(const std::string& raw) {
    const auto base = std::filesystem::path(raw).filename().string();
    std::string safe;
    safe.reserve(base.size());
    for (const char c : base) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-') {
            safe.push_back(c);
        } else {
            safe.push_back('_');
        }
    }
    if (safe.empty() || safe == "." || safe == "..") {
        return "artifact.bin";
    }
    return safe;
}

} // namespace

nlohmann::json ArtifactRecord::to_json() const {
    return {
        {"id", id},
        {"role", role},
        {"format", format},
        {"path", path},
        {"sha256", sha256},
        {"size_bytes", size_bytes},
        {"created_at_utc", created_at_utc},
        {"sidecar_files", sidecar_files},
        {"metadata", metadata},
    };
}

ArtifactStore::ArtifactStore(std::filesystem::path state_dir)
    : state_dir_(std::move(state_dir)),
      files_dir_(state_dir_ / "artifacts") {}

ArtifactStore::~ArtifactStore() {
    std::lock_guard lock(mutex_);
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

Result<void> ArtifactStore::init() {
    std::lock_guard lock(mutex_);
    std::error_code ec;
    std::filesystem::create_directories(files_dir_, ec);
    if (ec) {
        return make_error(ErrorCode::IoError,
                          std::format("Failed creating artifact directory: {}", ec.message()));
    }

    const auto db_path = state_dir_ / "gisk_state.db";
    if (sqlite3_open(db_path.c_str(), &db_) != SQLITE_OK) {
        const std::string msg = db_ ? sqlite3_errmsg(db_) : "unknown error";
        return make_error(ErrorCode::IoError, std::format("SQLite open failed: {}", msg));
    }

    const char* sql = R"sql(
        PRAGMA journal_mode=WAL;
        CREATE TABLE IF NOT EXISTS artifacts (
            id TEXT PRIMARY KEY,
            role TEXT NOT NULL,
            format TEXT NOT NULL,
            path TEXT NOT NULL,
            sha256 TEXT NOT NULL,
            size_bytes INTEGER NOT NULL,
            created_at_utc TEXT NOT NULL,
            sidecar_files_json TEXT NOT NULL,
            metadata_json TEXT NOT NULL
        );
    )sql";

    char* err_msg = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &err_msg) != SQLITE_OK) {
        std::string msg = err_msg ? err_msg : "SQLite schema error";
        sqlite3_free(err_msg);
        return make_error(ErrorCode::IoError, msg);
    }
    return {};
}

Result<void> ArtifactStore::persist(const ArtifactRecord& rec) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return make_error(ErrorCode::InternalError, "ArtifactStore not initialized");
    }

    const char* sql = R"sql(
        INSERT OR REPLACE INTO artifacts
        (id, role, format, path, sha256, size_bytes, created_at_utc, sidecar_files_json, metadata_json)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);
    )sql";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return make_error(ErrorCode::IoError, sqlite3_errmsg(db_));
    }

    const std::string sidecars_str = nlohmann::json(rec.sidecar_files).dump();
    const std::string meta_str = rec.metadata.dump();

    sqlite3_bind_text(stmt, 1, rec.id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, rec.role.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, rec.format.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, rec.path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, rec.sha256.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 6, static_cast<sqlite3_int64>(rec.size_bytes));
    sqlite3_bind_text(stmt, 7, rec.created_at_utc.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 8, sidecars_str.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 9, meta_str.c_str(), -1, SQLITE_TRANSIENT);

    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        return make_error(ErrorCode::IoError, sqlite3_errmsg(db_));
    }
    return {};
}

Result<ArtifactRecord> ArtifactStore::register_local(
    const std::filesystem::path& path,
    const std::string& role,
    const std::string& format_hint,
    std::span<const std::filesystem::path> allowed_roots,
    const nlohmann::json& metadata) {
    auto valid = core::validate_input_path(path);
    if (!valid) {
        return std::unexpected(valid.error());
    }
    if (!core::is_path_within_roots(*valid, allowed_roots) &&
        !core::is_path_within_roots(*valid, std::array{files_dir_})) {
        return make_error(ErrorCode::PathTraversalDenied,
                          std::format("Path '{}' is outside authorized roots", valid->string()));
    }

    auto ref = core::make_artifact_ref(role, *valid);
    if (!ref) {
        return std::unexpected(ref.error());
    }

    ArtifactRecord rec{
        .id = generate_artifact_id(),
        .role = role,
        .format = infer_format(*valid, format_hint),
        .path = valid->string(),
        .sha256 = std::move(ref->sha256),
        .size_bytes = ref->size_bytes,
        .created_at_utc = core::current_utc_iso8601(),
        .sidecar_files = discover_sidecars(*valid),
        .metadata = metadata,
    };

    if (auto p = persist(rec); !p) {
        return std::unexpected(p.error());
    }
    return rec;
}

Result<ArtifactRecord> ArtifactStore::store_uploaded(
    const std::string& filename,
    std::span<const std::byte> data,
    const std::string& role) {
    const std::string id = generate_artifact_id();
    const std::string safe = sanitize_filename(filename);
    const auto dest = files_dir_ / std::format("{}_{}", id, safe);

    std::ofstream out(dest, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return make_error(ErrorCode::IoError,
                          std::format("Failed creating artifact file: {}", dest.string()));
    }
    if (!data.empty()) {
        out.write(reinterpret_cast<const char*>(data.data()),
                  static_cast<std::streamsize>(data.size()));
    }
    out.close();
    if (!out.good()) {
        return make_error(ErrorCode::IoError, "Failed writing uploaded artifact");
    }

    auto hash = core::sha256_bytes(data);
    if (!hash) {
        return std::unexpected(hash.error());
    }

    ArtifactRecord rec{
        .id = id,
        .role = role,
        .format = infer_format(dest, ""),
        .path = dest.string(),
        .sha256 = std::move(*hash),
        .size_bytes = data.size(),
        .created_at_utc = core::current_utc_iso8601(),
        .sidecar_files = {},
        .metadata = {{"original_filename", safe}},
    };

    if (auto p = persist(rec); !p) {
        return std::unexpected(p.error());
    }
    return rec;
}

std::optional<ArtifactRecord> ArtifactStore::get(const std::string& id) const {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return std::nullopt;
    }

    const char* sql = R"sql(
        SELECT id, role, format, path, sha256, size_bytes, created_at_utc, sidecar_files_json, metadata_json
        FROM artifacts WHERE id = ?;
    )sql";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);

    std::optional<ArtifactRecord> res;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        auto col_str = [&](int c) -> std::string {
            const unsigned char* txt = sqlite3_column_text(stmt, c);
            return txt ? reinterpret_cast<const char*>(txt) : "";
        };
        ArtifactRecord rec;
        rec.id = col_str(0);
        rec.role = col_str(1);
        rec.format = col_str(2);
        rec.path = col_str(3);
        rec.sha256 = col_str(4);
        rec.size_bytes = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 5));
        rec.created_at_utc = col_str(6);
        try {
            rec.sidecar_files = nlohmann::json::parse(col_str(7)).get<std::vector<std::string>>();
            rec.metadata = nlohmann::json::parse(col_str(8));
        } catch (...) {}
        res = std::move(rec);
    }
    sqlite3_finalize(stmt);
    return res;
}

std::vector<ArtifactRecord> ArtifactStore::list() const {
    std::lock_guard lock(mutex_);
    std::vector<ArtifactRecord> out;
    if (db_ == nullptr) {
        return out;
    }

    const char* sql = R"sql(
        SELECT id, role, format, path, sha256, size_bytes, created_at_utc, sidecar_files_json, metadata_json
        FROM artifacts ORDER BY created_at_utc DESC;
    )sql";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return out;
    }
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        auto col_str = [&](int c) -> std::string {
            const unsigned char* txt = sqlite3_column_text(stmt, c);
            return txt ? reinterpret_cast<const char*>(txt) : "";
        };
        ArtifactRecord rec;
        rec.id = col_str(0);
        rec.role = col_str(1);
        rec.format = col_str(2);
        rec.path = col_str(3);
        rec.sha256 = col_str(4);
        rec.size_bytes = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 5));
        rec.created_at_utc = col_str(6);
        try {
            rec.sidecar_files = nlohmann::json::parse(col_str(7)).get<std::vector<std::string>>();
            rec.metadata = nlohmann::json::parse(col_str(8));
        } catch (...) {}
        out.push_back(std::move(rec));
    }
    sqlite3_finalize(stmt);
    return out;
}

Result<std::filesystem::path> ArtifactStore::resolve_input(
    const std::string& id_or_path,
    std::span<const std::filesystem::path> allowed_roots) const {
    if (id_or_path.starts_with("art_")) {
        auto rec = get(id_or_path);
        if (!rec) {
            return make_error(ErrorCode::FileNotFound,
                              std::format("Artifact ID not found: {}", id_or_path));
        }
        return core::validate_input_path(rec->path);
    }

    auto valid = core::validate_input_path(id_or_path);
    if (!valid) {
        return std::unexpected(valid.error());
    }
    if (!core::is_path_within_roots(*valid, allowed_roots) &&
        !core::is_path_within_roots(*valid, std::array{files_dir_})) {
        return make_error(ErrorCode::PathTraversalDenied,
                          std::format("Path '{}' is outside authorized roots", valid->string()));
    }
    return valid;
}

std::filesystem::path ArtifactStore::allocate_output_path(const std::string& filename) const {
    return files_dir_ / std::format("{}_{}", generate_artifact_id(), sanitize_filename(filename));
}

} // namespace gisk::server
