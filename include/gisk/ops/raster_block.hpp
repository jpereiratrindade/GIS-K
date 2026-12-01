#pragma once

#include "gisk/core/error.hpp"

#include <gdal_priv.h>

#include <concepts>
#include <cstddef>
#include <format>
#include <mdspan>
#include <type_traits>
#include <vector>

namespace gisk::ops {

template <typename T>
concept RasterPixelType = std::same_as<T, std::uint8_t> ||
                          std::same_as<T, std::int16_t> ||
                          std::same_as<T, std::uint16_t> ||
                          std::same_as<T, std::int32_t> ||
                          std::same_as<T, std::uint32_t> ||
                          std::same_as<T, float> ||
                          std::same_as<T, double>;

template <RasterPixelType T>
[[nodiscard]] constexpr GDALDataType to_gdal_data_type() noexcept {
    if constexpr (std::same_as<T, std::uint8_t>) return GDT_Byte;
    else if constexpr (std::same_as<T, std::int16_t>) return GDT_Int16;
    else if constexpr (std::same_as<T, std::uint16_t>) return GDT_UInt16;
    else if constexpr (std::same_as<T, std::int32_t>) return GDT_Int32;
    else if constexpr (std::same_as<T, std::uint32_t>) return GDT_UInt32;
    else if constexpr (std::same_as<T, float>) return GDT_Float32;
    else if constexpr (std::same_as<T, double>) return GDT_Float64;
}

/// Owning 2D raster window buffer with a C++26 std::mdspan view.
template <RasterPixelType T>
class RasterWindow {
public:
    using mdspan_type = std::mdspan<const T, std::dextents<std::size_t, 2>>;

    RasterWindow(std::vector<T> data, std::size_t rows, std::size_t cols)
        : data_(std::move(data)), rows_(rows), cols_(cols) {}

    [[nodiscard]] mdspan_type view() const noexcept {
        return mdspan_type(data_.data(), rows_, cols_);
    }

    [[nodiscard]] std::size_t rows() const noexcept { return rows_; }
    [[nodiscard]] std::size_t cols() const noexcept { return cols_; }
    [[nodiscard]] const std::vector<T>& buffer() const noexcept { return data_; }

private:
    std::vector<T> data_;
    std::size_t rows_;
    std::size_t cols_;
};

/// Reads a rectangular window from a GDALRasterBand into a RasterWindow<T> exposed via std::mdspan.
template <RasterPixelType T>
[[nodiscard]] Result<RasterWindow<T>> read_raster_window(
    GDALRasterBand* band,
    int x_off,
    int y_off,
    int width,
    int height) {
    if (band == nullptr) {
        return make_error(ErrorCode::InvalidArgument, "Raster band pointer is null");
    }
    if (width <= 0 || height <= 0 || x_off < 0 || y_off < 0) {
        return make_error(ErrorCode::InvalidArgument,
                          std::format("Invalid raster window ({}, {}, {}x{})",
                                      x_off, y_off, width, height));
    }
    if (x_off + width > band->GetXSize() || y_off + height > band->GetYSize()) {
        return make_error(ErrorCode::InvalidArgument,
                          "Requested raster window exceeds band dimensions");
    }

    const auto rows = static_cast<std::size_t>(height);
    const auto cols = static_cast<std::size_t>(width);
    std::vector<T> buffer(rows * cols);

    const CPLErr err = band->RasterIO(
        GF_Read,
        x_off,
        y_off,
        width,
        height,
        buffer.data(),
        width,
        height,
        to_gdal_data_type<T>(),
        0,
        0);

    if (err != CE_None) {
        return make_error(ErrorCode::GdalError, "GDALRasterBand::RasterIO failed");
    }

    return RasterWindow<T>(std::move(buffer), rows, cols);
}

} // namespace gisk::ops
