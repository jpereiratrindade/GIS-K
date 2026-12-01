#include "gisk/server/preview.hpp"
#include "gisk/core/integrity.hpp"
#include "gisk/core/raii.hpp"

#include <cpl_conv.h>
#include <cpl_vsi.h>
#include <gdal_priv.h>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <vector>

namespace gisk::server {

namespace {

std::string base64_encode(const std::uint8_t* data, std::size_t len) {
    if (len == 0) {
        return {};
    }
    const std::size_t out_len = 4 * ((len + 2) / 3);
    std::string out(out_len, '\0');
    const int actual = EVP_EncodeBlock(
        reinterpret_cast<unsigned char*>(out.data()),
        data,
        static_cast<int>(len));
    if (actual > 0) {
        out.resize(static_cast<std::size_t>(actual));
    }
    return out;
}

} // namespace

Result<nlohmann::json> render_raster_preview(
    const std::filesystem::path& raster_path,
    int max_dim,
    std::span<const std::filesystem::path> allowed_roots) {
    core::ensure_gdal_registered();

    auto valid = core::validate_input_path(raster_path);
    if (!valid) {
        return std::unexpected(valid.error());
    }
    if (!core::is_path_within_roots(*valid, allowed_roots)) {
        return make_error(ErrorCode::PathTraversalDenied,
                          "Preview path is outside allowed roots");
    }

    core::UniqueDataset src_ds(static_cast<GDALDataset*>(
        GDALOpenEx(valid->c_str(), GDAL_OF_RASTER | GDAL_OF_READONLY,
                   nullptr, nullptr, nullptr)));
    if (!src_ds) {
        return make_error(ErrorCode::UnsupportedFormat,
                          std::format("Cannot open raster for preview: {}", valid->string()));
    }

    const int src_w = src_ds->GetRasterXSize();
    const int src_h = src_ds->GetRasterYSize();
    const int bands = src_ds->GetRasterCount();
    if (src_w <= 0 || src_h <= 0 || bands <= 0) {
        return make_error(ErrorCode::InvalidArgument, "Empty raster");
    }

    const int clamped_max = std::clamp(max_dim, 64, 2400);
    const double scale = std::min(1.0, static_cast<double>(clamped_max) /
                                       static_cast<double>(std::max(src_w, src_h)));
    const int out_w = std::max(1, static_cast<int>(std::lround(src_w * scale)));
    const int out_h = std::max(1, static_cast<int>(std::lround(src_h * scale)));
    const std::size_t npix = static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h);

    GDALDriver* mem_drv = GetGDALDriverManager()->GetDriverByName("MEM");
    GDALDriver* png_drv = GetGDALDriverManager()->GetDriverByName("PNG");
    if (mem_drv == nullptr || png_drv == nullptr) {
        return make_error(ErrorCode::InternalError, "MEM or PNG GDAL driver unavailable");
    }

    // Build RGBA MEM dataset
    core::UniqueDataset mem_ds(mem_drv->Create("", out_w, out_h, 4, GDT_Byte, nullptr));
    if (!mem_ds) {
        return make_error(ErrorCode::InternalError, "Failed creating preview MEM dataset");
    }

    std::vector<std::uint8_t> r(npix, 0), g(npix, 0), b(npix, 0), a(npix, 255);

    if (bands == 1) {
        // Thematic mask visualization: class 0 -> transparent, class 1 -> bright emerald, others -> palette, 255 -> transparent
        std::vector<std::uint8_t> cls(npix, 0);
        if (src_ds->GetRasterBand(1)->RasterIO(
                GF_Read, 0, 0, src_w, src_h, cls.data(), out_w, out_h, GDT_Byte, 0, 0) != CE_None) {
            return make_error(ErrorCode::GdalError, "Failed reading raster band for preview");
        }
        for (std::size_t i = 0; i < npix; ++i) {
            const std::uint8_t v = cls[i];
            if (v == 0 || v == 255) {
                a[i] = 0;
            } else if (v == 1) {
                r[i] = 34;
                g[i] = 197;
                b[i] = 94;
                a[i] = 185;
            } else {
                r[i] = static_cast<std::uint8_t>((v * 67) % 255);
                g[i] = static_cast<std::uint8_t>((v * 131) % 255);
                b[i] = static_cast<std::uint8_t>((v * 197) % 255);
                a[i] = 185;
            }
        }
    } else {
        auto read_resampled = [&](int idx, std::vector<std::uint8_t>& dst) {
            return src_ds->GetRasterBand(idx)->RasterIO(
                       GF_Read, 0, 0, src_w, src_h, dst.data(), out_w, out_h, GDT_Byte, 0, 0) == CE_None;
        };
        if (!read_resampled(1, r) ||
            !read_resampled(std::min(2, bands), g) ||
            !read_resampled(std::min(3, bands), b)) {
            return make_error(ErrorCode::GdalError, "Failed reading RGB bands for preview");
        }
        if (bands >= 4) {
            read_resampled(4, a);
        }
    }

    auto write_mem = [&](int idx, std::vector<std::uint8_t>& buf) {
        return mem_ds->GetRasterBand(idx)->RasterIO(
                   GF_Write, 0, 0, out_w, out_h, buf.data(), out_w, out_h, GDT_Byte, 0, 0) == CE_None;
    };
    if (!write_mem(1, r) || !write_mem(2, g) || !write_mem(3, b) || !write_mem(4, a)) {
        return make_error(ErrorCode::GdalError, "Failed writing RGBA preview bands");
    }

    const std::string vsi_path = std::format("/vsimem/gisk_preview_{}.png",
                                             reinterpret_cast<std::uintptr_t>(src_ds.get()));
    core::UniqueDataset png_ds(png_drv->CreateCopy(vsi_path.c_str(), mem_ds.get(), FALSE, nullptr, nullptr, nullptr));
    if (!png_ds) {
        VSIUnlink(vsi_path.c_str());
        return make_error(ErrorCode::GdalError, "Failed encoding preview PNG");
    }
    png_ds.reset();

    vsi_l_offset len = 0;
    GByte* raw = VSIGetMemFileBuffer(vsi_path.c_str(), &len, TRUE);
    if (raw == nullptr) {
        return make_error(ErrorCode::InternalError, "VSIGetMemFileBuffer returned null");
    }
    std::string b64 = base64_encode(raw, static_cast<std::size_t>(len));
    CPLFree(raw);

    std::array<double, 6> gt{};
    const bool has_gt = (src_ds->GetGeoTransform(gt.data()) == CE_None);
    nlohmann::json out{
        {"width", out_w},
        {"height", out_h},
        {"source_width", src_w},
        {"source_height", src_h},
        {"bands", bands},
        {"image_base64", std::move(b64)},
    };
    if (has_gt) {
        out["geotransform"] = gt;
        out["extent"] = {
            {"min_x", gt[0]},
            {"max_y", gt[3]},
            {"max_x", gt[0] + src_w * gt[1]},
            {"min_y", gt[3] + src_h * gt[5]},
        };
    }
    return out;
}

} // namespace gisk::server
