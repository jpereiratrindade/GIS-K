#include "gisk/core/integrity.hpp"

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <string_view>

namespace gisk::core {

namespace {

struct EvpMdCtxDeleter {
    void operator()(EVP_MD_CTX* ctx) const noexcept {
        if (ctx != nullptr) {
            EVP_MD_CTX_free(ctx);
        }
    }
};
using UniqueEvpMdCtx = std::unique_ptr<EVP_MD_CTX, EvpMdCtxDeleter>;

[[nodiscard]] std::string to_hex(std::span<const unsigned char> bytes) {
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const unsigned char b : bytes) {
        std::format_to(std::back_inserter(out), "{:02x}", b);
    }
    return out;
}

[[nodiscard]] bool has_null_byte(const std::filesystem::path& p) {
    const auto& native = p.native();
    return native.find('\0') != std::string::npos;
}

[[nodiscard]] bool is_within_root(const std::filesystem::path& target,
                                  const std::filesystem::path& root) {
    std::error_code ec;
    const auto canon_root = std::filesystem::weakly_canonical(root, ec);
    if (ec) {
        return false;
    }
    const auto canon_target = std::filesystem::weakly_canonical(target, ec);
    if (ec) {
        return false;
    }

    auto [root_it, target_it] = std::ranges::mismatch(canon_root, canon_target);
    return root_it == canon_root.end();
}

} // namespace

Result<std::string> sha256_bytes(std::span<const std::byte> data) {
    UniqueEvpMdCtx ctx(EVP_MD_CTX_new());
    if (!ctx) {
        return make_error(ErrorCode::InternalError, "Failed to allocate OpenSSL EVP_MD_CTX");
    }

    if (EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) {
        return make_error(ErrorCode::InternalError, "EVP_DigestInit_ex(SHA-256) failed");
    }

    if (!data.empty() &&
        EVP_DigestUpdate(ctx.get(), data.data(), data.size()) != 1) {
        return make_error(ErrorCode::InternalError, "EVP_DigestUpdate failed");
    }

    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_len = 0;
    if (EVP_DigestFinal_ex(ctx.get(), digest.data(), &digest_len) != 1) {
        return make_error(ErrorCode::InternalError, "EVP_DigestFinal_ex failed");
    }

    return to_hex(std::span<const unsigned char>{digest.data(), digest_len});
}

Result<std::string> sha256_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return make_error(ErrorCode::IoError,
                          std::format("Cannot open file for hashing: {}", path.string()));
    }

    UniqueEvpMdCtx ctx(EVP_MD_CTX_new());
    if (!ctx) {
        return make_error(ErrorCode::InternalError, "Failed to allocate OpenSSL EVP_MD_CTX");
    }

    if (EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) {
        return make_error(ErrorCode::InternalError, "EVP_DigestInit_ex(SHA-256) failed");
    }

    std::array<char, 65536> buffer{};
    while (file.good()) {
        file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto bytes_read = static_cast<std::size_t>(file.gcount());
        if (bytes_read > 0) {
            if (EVP_DigestUpdate(ctx.get(), buffer.data(), bytes_read) != 1) {
                return make_error(ErrorCode::InternalError, "EVP_DigestUpdate failed");
            }
        }
    }

    if (file.bad()) {
        return make_error(ErrorCode::IoError,
                          std::format("Read error while hashing: {}", path.string()));
    }

    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_len = 0;
    if (EVP_DigestFinal_ex(ctx.get(), digest.data(), &digest_len) != 1) {
        return make_error(ErrorCode::InternalError, "EVP_DigestFinal_ex failed");
    }

    return to_hex(std::span<const unsigned char>{digest.data(), digest_len});
}

Result<std::filesystem::path> validate_input_path(
    const std::filesystem::path& path,
    const std::optional<std::filesystem::path>& allowed_root) {
    if (path.empty() || has_null_byte(path)) {
        return make_error(ErrorCode::InvalidPath, "Input path is empty or contains null bytes");
    }

    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return make_error(ErrorCode::FileNotFound,
                          std::format("Input file not found: {}", path.string()));
    }

    if (!std::filesystem::is_regular_file(path, ec)) {
        return make_error(ErrorCode::InvalidPath,
                          std::format("Input path is not a regular file: {}", path.string()));
    }

    const auto canon = std::filesystem::canonical(path, ec);
    if (ec) {
        return make_error(ErrorCode::InvalidPath,
                          std::format("Failed to canonicalize input path: {}", path.string()));
    }

    if (allowed_root.has_value() && !is_within_root(canon, *allowed_root)) {
        return make_error(ErrorCode::PathTraversalDenied,
                          std::format("Input path '{}' escapes allowed root '{}'",
                                      canon.string(), allowed_root->string()));
    }

    return canon;
}

Result<std::filesystem::path> validate_output_path(
    const std::filesystem::path& path,
    const std::optional<std::filesystem::path>& allowed_root) {
    if (path.empty() || has_null_byte(path)) {
        return make_error(ErrorCode::InvalidPath, "Output path is empty or contains null bytes");
    }

    std::error_code ec;
    if (std::filesystem::exists(path, ec) && std::filesystem::is_directory(path, ec)) {
        return make_error(ErrorCode::InvalidPath,
                          std::format("Output path is a directory: {}", path.string()));
    }

    const auto abs_path = std::filesystem::weakly_canonical(path, ec);
    if (ec) {
        return make_error(ErrorCode::InvalidPath,
                          std::format("Failed to resolve output path: {}", path.string()));
    }

    if (allowed_root.has_value() && !is_within_root(abs_path, *allowed_root)) {
        return make_error(ErrorCode::PathTraversalDenied,
                          std::format("Output path '{}' escapes allowed root '{}'",
                                      abs_path.string(), allowed_root->string()));
    }

    return abs_path;
}

bool is_path_within_roots(
    const std::filesystem::path& path,
    std::span<const std::filesystem::path> allowed_roots) {
    if (allowed_roots.empty()) {
        return true;
    }
    for (const auto& root : allowed_roots) {
        if (is_within_root(path, root)) {
            return true;
        }
    }
    return false;
}

} // namespace gisk::core
