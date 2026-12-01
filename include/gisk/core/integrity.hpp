#pragma once

#include "gisk/core/error.hpp"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <string>

namespace gisk::core {

/// Computes lowercase hex SHA-256 digest of a byte span using OpenSSL EVP.
[[nodiscard]] Result<std::string> sha256_bytes(std::span<const std::byte> data);

/// Computes lowercase hex SHA-256 digest of a regular file without loading it all into memory.
[[nodiscard]] Result<std::string> sha256_file(const std::filesystem::path& path);

/// Validates an input file path: rejects empty paths, null bytes, non-regular files,
/// and optionally enforces containment within `allowed_root` (preventing path traversal).
[[nodiscard]] Result<std::filesystem::path> validate_input_path(
    const std::filesystem::path& path,
    const std::optional<std::filesystem::path>& allowed_root = std::nullopt);

/// Validates an output file path: rejects empty paths, null bytes, existing directories,
/// and optionally enforces containment within `allowed_root` (preventing path traversal).
[[nodiscard]] Result<std::filesystem::path> validate_output_path(
    const std::filesystem::path& path,
    const std::optional<std::filesystem::path>& allowed_root = std::nullopt);

/// Checks if `path` is contained within at least one of `allowed_roots`.
/// If `allowed_roots` is empty, returns true.
[[nodiscard]] bool is_path_within_roots(
    const std::filesystem::path& path,
    std::span<const std::filesystem::path> allowed_roots);

} // namespace gisk::core
