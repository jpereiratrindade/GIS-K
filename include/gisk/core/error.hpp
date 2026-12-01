#pragma once

#include <expected>
#include <format>
#include <source_location>
#include <string>
#include <string_view>

namespace gisk {

enum class ErrorCode {
    InvalidArgument,
    InvalidPath,
    PathTraversalDenied,
    FileNotFound,
    IoError,
    UnsupportedFormat,
    MissingSpatialReference,
    AlignmentMismatch,
    InvalidGeometry,
    ResourceLimitExceeded,
    GdalError,
    InternalError,
};

[[nodiscard]] constexpr std::string_view to_string(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::InvalidArgument:         return "INVALID_ARGUMENT";
        case ErrorCode::InvalidPath:             return "INVALID_PATH";
        case ErrorCode::PathTraversalDenied:     return "PATH_TRAVERSAL_DENIED";
        case ErrorCode::FileNotFound:            return "FILE_NOT_FOUND";
        case ErrorCode::IoError:                 return "IO_ERROR";
        case ErrorCode::UnsupportedFormat:       return "UNSUPPORTED_FORMAT";
        case ErrorCode::MissingSpatialReference: return "MISSING_SPATIAL_REFERENCE";
        case ErrorCode::AlignmentMismatch:       return "ALIGNMENT_MISMATCH";
        case ErrorCode::InvalidGeometry:         return "INVALID_GEOMETRY";
        case ErrorCode::ResourceLimitExceeded:   return "RESOURCE_LIMIT_EXCEEDED";
        case ErrorCode::GdalError:               return "GDAL_ERROR";
        case ErrorCode::InternalError:           return "INTERNAL_ERROR";
    }
    return "UNKNOWN_ERROR";
}

struct Error {
    ErrorCode code;
    std::string message;
    std::source_location location = std::source_location::current();

    [[nodiscard]] std::string format() const {
        return std::format("[{}] {} ({}:{})",
                           to_string(code),
                           message,
                           location.file_name(),
                           location.line());
    }
};

template <typename T>
using Result = std::expected<T, Error>;

[[nodiscard]] inline std::unexpected<Error> make_error(
    ErrorCode code,
    std::string message,
    std::source_location loc = std::source_location::current()) {
    return std::unexpected<Error>{Error{code, std::move(message), loc}};
}

} // namespace gisk
