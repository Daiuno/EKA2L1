// SPDX-License-Identifier: GPL-3.0-or-later
//
// Implementation of the EKA2L1 libretro extension API
// (see libretro_eka2l1.h). The semantics are deliberately a 1:1 mirror of
// `eka2l1::android::launcher` so an existing Android-savvy frontend can
// drive this core without surprises.

#include "libretro_eka2l1.h"
#include "libretro_engine.h"
#include "libretro_internal.h"
#include "libretro_input.h"
#include "libretro_options.h"
#include "libretro_paths.h"

#include <common/cvt.h>
#include <common/crypt.h>
#include <common/fileutils.h>
#include <common/algorithm.h>
#include <common/buffer.h>
#include <common/ini.h>
#include <common/path.h>
#include <common/types.h>
#include <config/config.h>
// `vfs/vfs.h` must precede `kernel/kernel.h` and `applist.h` — they reference
// `symfile` and `drive_action` from this header without including it.
#include <vfs/vfs.h>
#include <kernel/kernel.h>
#include <loader/mbm.h>
#include <loader/mif.h>
#include <loader/nvg.h>
#include <loader/sis.h>
#include <loader/sis_fields.h>
#include <loader/sis_old.h>
#include <loader/svgb.h>
#include <package/manager.h>
#include <package/registry.h>
#include <services/applist/applist.h>
#include <services/fbs/bitmap.h>
#include <services/fbs/fbs.h>
#include <services/framework.h>
#include <system/devices.h>
#include <system/epoc.h>
#include <system/installation/common.h>
#include <system/installation/firmware.h>
#include <system/installation/rpkg.h>
#include <utils/apacmd.h>
#include <utils/bafl.h>

#include <lunasvg.h>

#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace eka2l1::libretro {

// ---------------------------------------------------------------------------
// Per-helper string buffer caches. We return raw `const char *` from the
// public API; the storage must outlive the call but is allowed to be
// invalidated by the next call to the same helper. Each list helper owns its
// own backing vectors keyed off the buffer of returned entries.
// ---------------------------------------------------------------------------
namespace {

struct device_list_cache {
    std::vector<retro_eka2l1_device_entry> entries;
    std::vector<std::string> firmware_codes;
    std::vector<std::string> manufacturers;
    std::vector<std::string> models;
    std::vector<std::string> symbian_platforms;
};

struct game_slot_cache {
    retro_eka2l1_game_entry entry{};
    std::string short_caption;
    std::string long_caption;
    std::string app_path;
    std::vector<std::uint8_t> icon_png;
    std::vector<retro_eka2l1_install_game_package> packages;
    std::vector<std::string> package_names;
    std::vector<std::string> vendor_names;
    std::string compatible_firmware_code;
    std::string compatible_manufacturer;
    std::string compatible_model;
    std::string compatible_symbian_platform;
};

struct game_list_cache {
    std::vector<retro_eka2l1_game_entry> entries;
    std::vector<game_slot_cache> slots;
};

device_list_cache  g_devices_cache;
game_list_cache    g_games_cache;
std::string        g_storage_dir_cache;
std::string        g_engine_version_cache;

struct screen_size_px {
    std::uint32_t width  = 0;
    std::uint32_t height = 0;
};

bool is_device_probably_s80(const ::eka2l1::device &dvc) {
    static const char *const s80_codes[] = {"RAE-6", "RA-2", "RA-8"};
    for (const char *code : s80_codes) {
        if (::eka2l1::common::compare_ignore_case(code, dvc.firmware_code.c_str()) == 0) {
            return true;
        }
    }
    return false;
}

screen_size_px fallback_device_screen_size(const ::eka2l1::device &dvc) {
    if (is_device_probably_s80(dvc)) {
        return {640, 200};
    }
    return {176, 208};
}

const ::eka2l1::device *find_device_by_firmware_code(::eka2l1::device_manager *mngr,
    const char *code, std::size_t *out_index) {
    if (!mngr || !code || !code[0]) {
        return nullptr;
    }

    auto &devs = mngr->get_devices();
    for (std::size_t i = 0; i < devs.size(); ++i) {
        if (::eka2l1::common::compare_ignore_case(code, devs[i].firmware_code.c_str()) == 0) {
            if (out_index) {
                *out_index = i;
            }
            return &devs[i];
        }
    }

    return nullptr;
}

struct symbian_version_info {
    std::uint8_t os_major = 0;
    std::uint8_t os_minor = 0;
    const char *platform = "Unknown";
};

symbian_version_info symbian_version_from_epocver(const epocver ver) {
    switch (ver) {
    case epocver::epocu6:
        return {5, 0, "EPOC 5"};
    case epocver::epoc6:
        return {6, 0, "S60v1"};
    case epocver::epoc7:
        return {7, 0, "S60 7.0"};
    case epocver::epoc80:
        return {8, 0, "S60v2"};
    case epocver::epoc81a:
        return {8, 1, "S60v2 FP1"};
    case epocver::epoc81b:
        return {8, 1, "S60v2 FP2"};
    case epocver::epoc93fp1:
        return {9, 1, "S60v3 FP1"};
    case epocver::epoc93fp2:
        return {9, 3, "S60v3 FP2"};
    case epocver::epoc94:
        return {9, 4, "S60v5"};
    case epocver::epoc95:
        return {9, 5, "Symbian^3"};
    case epocver::epoc10:
        return {10, 0, "Belle"};
    default:
        break;
    }
    return {};
}

void apply_symbian_version_to_entry(retro_eka2l1_device_entry &e,
                                    const epocver ver,
                                    std::string &platform_storage) {
    const symbian_version_info info = symbian_version_from_epocver(ver);
    e.symbian_os_major = info.os_major;
    e.symbian_os_minor = info.os_minor;
    platform_storage = info.platform;
    e.symbian_platform = platform_storage.c_str();
}

// Reads SCR_WIDTH1 / SCR_HEIGHT1 from the firmware wsini on disk (no GL / WS boot).
screen_size_px read_device_default_screen(const std::string &storage,
                                          const ::eka2l1::device &dvc) {
    const screen_size_px fallback = fallback_device_screen_size(dvc);
    const std::string wsini_path = ::eka2l1::add_path(storage,
        ::eka2l1::add_path("drives/z",
            ::eka2l1::add_path(::eka2l1::common::lowercase_string(dvc.firmware_code),
                "system/data/wsini.ini")));

    if (!::eka2l1::common::exists(wsini_path)) {
        return fallback;
    }

    ::eka2l1::common::ini_file wsini;
    if (wsini.load(wsini_path.c_str()) != 0) {
        return fallback;
    }

    ::eka2l1::common::ini_node *screen_node = nullptr;
    if (auto screen0 = wsini.find("SCREEN0")) {
        if (::eka2l1::common::ini_section::is_my_type(screen0)) {
            screen_node = screen0.get();
        }
    }
    if (!screen_node) {
        screen_node = reinterpret_cast<::eka2l1::common::ini_node *>(&wsini);
    }

    auto *section = screen_node->get_as<::eka2l1::common::ini_section>();
    if (!section) {
        return fallback;
    }

    screen_size_px out = fallback;
    if (auto mode_w = section->find("SCR_WIDTH1")) {
        mode_w->get_as<::eka2l1::common::ini_pair>()->get(&out.width, 1, 0);
    }
    if (auto mode_h = section->find("SCR_HEIGHT1")) {
        mode_h->get_as<::eka2l1::common::ini_pair>()->get(&out.height, 1, 0);
    }
    if (out.width == 0) {
        out.width = fallback.width;
    }
    if (out.height == 0) {
        out.height = fallback.height;
    }
    return out;
}

constexpr std::uint32_t ICON_TARGET_MAX_PX = 600;

::eka2l1::fbs_server *resolve_fbs_server(::eka2l1::libretro::core_state &st) {
    if (!st.symsys) {
        return nullptr;
    }
    auto *kern = st.symsys->get_kernel_system();
    if (!kern) {
        return nullptr;
    }
    return reinterpret_cast<::eka2l1::fbs_server *>(
        kern->get_by_name<::eka2l1::service::server>(
            ::eka2l1::epoc::get_fbs_server_name_by_epocver(kern->get_epoc_version())));
}

void fit_icon_dimensions(std::uint32_t &w, std::uint32_t &h) {
    if (w == 0 || h == 0) {
        return;
    }
    const std::uint32_t cur_max = std::max(w, h);
    const float scale = static_cast<float>(ICON_TARGET_MAX_PX) / static_cast<float>(cur_max);
    w = static_cast<std::uint32_t>(static_cast<float>(w) * scale + 0.5f);
    h = static_cast<std::uint32_t>(static_cast<float>(h) * scale + 0.5f);
    if (w == 0) {
        w = 1;
    }
    if (h == 0) {
        h = 1;
    }
}

void scale_rgba_nearest(const std::uint8_t *src, std::uint32_t sw, std::uint32_t sh,
                        std::uint32_t dw, std::uint32_t dh, std::vector<std::uint8_t> &dst) {
    dst.resize(static_cast<std::size_t>(dw) * static_cast<std::size_t>(dh) * 4);
    for (std::uint32_t y = 0; y < dh; ++y) {
        const std::uint32_t sy = (y * sh) / dh;
        for (std::uint32_t x = 0; x < dw; ++x) {
            const std::uint32_t sx = (x * sw) / dw;
            const std::size_t src_off = (static_cast<std::size_t>(sy) * sw + sx) * 4;
            const std::size_t dst_off = (static_cast<std::size_t>(y) * dw + x) * 4;
            dst[dst_off + 0] = src[src_off + 0];
            dst[dst_off + 1] = src[src_off + 1];
            dst[dst_off + 2] = src[src_off + 2];
            dst[dst_off + 3] = src[src_off + 3];
        }
    }
}

void apply_icon_mask_alpha(std::vector<std::uint8_t> &rgba, std::uint32_t w, std::uint32_t h,
                           const std::uint8_t *mask_rgba) {
    const std::size_t pixels = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    for (std::size_t i = 0; i < pixels; ++i) {
        const std::size_t off = i * 4;
        // Symbian mask bitmap: luminance in R after convert_to_rgba8888(..., make_standard_mask=true).
        const std::uint8_t mask_val = mask_rgba[off];
        rgba[off + 3] = static_cast<std::uint8_t>(255 - mask_val);
    }
}

bool encode_rgba_as_png(const std::vector<std::uint8_t> &rgba, std::uint32_t w, std::uint32_t h,
                        std::vector<std::uint8_t> &png_out) {
    if (rgba.empty() || w == 0 || h == 0) {
        return false;
    }
    int png_len = 0;
    unsigned char *png_mem = stbi_write_png_to_mem(
        rgba.data(), static_cast<int>(w * 4),
        static_cast<int>(w), static_cast<int>(h), 4, &png_len);
    if (!png_mem || png_len <= 0) {
        return false;
    }
    png_out.assign(png_mem, png_mem + png_len);
    STBIW_FREE(png_mem);
    return true;
}

bool finalize_icon_rgba(std::vector<std::uint8_t> rgba, std::uint32_t src_w, std::uint32_t src_h,
                        std::vector<std::uint8_t> &png_out) {
    if (rgba.empty() || src_w == 0 || src_h == 0) {
        return false;
    }
    std::uint32_t dst_w = src_w;
    std::uint32_t dst_h = src_h;
    fit_icon_dimensions(dst_w, dst_h);
    if (dst_w != src_w || dst_h != src_h) {
        std::vector<std::uint8_t> scaled;
        scale_rgba_nearest(rgba.data(), src_w, src_h, dst_w, dst_h, scaled);
        rgba = std::move(scaled);
    }
    return encode_rgba_as_png(rgba, dst_w, dst_h, png_out);
}

std::string clean_base64_payload(const char *begin, const char *end) {
    std::string cleaned;
    cleaned.reserve(static_cast<std::size_t>(end - begin));
    for (const char *p = begin; p != end; ++p) {
        const char c = *p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            continue;
        }
        cleaned.push_back(c);
    }
    while (cleaned.size() % 4 != 0) {
        cleaned.push_back('=');
    }
    return cleaned;
}

bool extract_svg_embedded_image_base64(const std::string &svg_text, std::string &base64_out) {
    static constexpr const char *k_marker = "base64,";
    const std::size_t marker_pos = svg_text.find(k_marker);
    if (marker_pos == std::string::npos) {
        return false;
    }

    const char *payload_begin = svg_text.data() + marker_pos + std::strlen(k_marker);
    const char *payload_end = payload_begin;
    const char *const svg_end = svg_text.data() + svg_text.size();
    while (payload_end < svg_end && *payload_end != '"' && *payload_end != '\'') {
        ++payload_end;
    }
    if (payload_end == payload_begin) {
        return false;
    }

    base64_out = clean_base64_payload(payload_begin, payload_end);
    return !base64_out.empty();
}

bool decode_rgba_from_svg_embedded_image(const std::string &svg_text,
                                         std::vector<std::uint8_t> &rgba,
                                         std::uint32_t &out_w, std::uint32_t &out_h) {
    std::string base64_payload;
    if (!extract_svg_embedded_image_base64(svg_text, base64_payload)) {
        return false;
    }

    const std::size_t image_size = ::eka2l1::crypt::base64_decode(
        reinterpret_cast<const std::uint8_t *>(base64_payload.data()), base64_payload.size(),
        nullptr, 0);
    if (image_size == 0) {
        return false;
    }

    std::vector<std::uint8_t> image_bytes(image_size);
    if (::eka2l1::crypt::base64_decode(
            reinterpret_cast<const std::uint8_t *>(base64_payload.data()), base64_payload.size(),
            reinterpret_cast<char *>(image_bytes.data()), image_bytes.size()) != image_size) {
        return false;
    }

    int width = 0;
    int height = 0;
    int channels = 0;
    unsigned char *pixels = stbi_load_from_memory(
        image_bytes.data(), static_cast<int>(image_bytes.size()),
        &width, &height, &channels, 4);
    if (!pixels || width <= 0 || height <= 0) {
        if (pixels) {
            stbi_image_free(pixels);
        }
        return false;
    }

    out_w = static_cast<std::uint32_t>(width);
    out_h = static_cast<std::uint32_t>(height);
    const std::size_t rgba_size = static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h) * 4;
    rgba.assign(pixels, pixels + rgba_size);
    stbi_image_free(pixels);
    return true;
}

bool decode_rgba_from_mif(::eka2l1::io_system *io,
                          const ::eka2l1::apa_app_registry &reg,
                          std::vector<std::uint8_t> &rgba, std::uint32_t &out_w,
                          std::uint32_t &out_h) {
    ::eka2l1::symfile file_route = io->open_file(reg.icon_file_path, READ_MODE | BIN_MODE);
    if (!file_route) {
        return false;
    }

    ::eka2l1::ro_file_stream file_stream(file_route.get());
    ::eka2l1::loader::mif_file file_mif(
        reinterpret_cast<::eka2l1::common::ro_stream *>(&file_stream));
    if (!file_mif.do_parse()) {
        return false;
    }

    int entry_size = 0;
    if (!file_mif.read_mif_entry(0, nullptr, entry_size) || entry_size <= 0) {
        return false;
    }

    std::vector<std::uint8_t> entry_data(static_cast<std::size_t>(entry_size));
    if (!file_mif.read_mif_entry(0, entry_data.data(), entry_size)) {
        return false;
    }

    ::eka2l1::common::ro_buf_stream inside_stream(entry_data.data(), entry_data.size());
    ::eka2l1::loader::mif_icon_header header{};
    if (inside_stream.read(&header, sizeof(header)) != sizeof(header)) {
        return false;
    }

    if (header.type == ::eka2l1::loader::mif_icon_type_bmp) {
        return false;
    }

    ::eka2l1::common::wo_growable_buf_stream svg_stream;
    std::vector<::eka2l1::loader::svgb_convert_error_description> svg_errors;
    std::vector<::eka2l1::loader::nvg_convert_error_description> nvg_errors;

    if (header.type == ::eka2l1::loader::mif_icon_type_svg) {
        if (!::eka2l1::loader::convert_svgb_to_svg(inside_stream, svg_stream, svg_errors)) {
            if (!svg_errors.empty() &&
                svg_errors[0].reason_ == ::eka2l1::loader::svgb_convert_error_invalid_file) {
                const char *raw = reinterpret_cast<const char *>(entry_data.data()) +
                    sizeof(::eka2l1::loader::mif_icon_header);
                const std::size_t raw_len = entry_data.size() - sizeof(::eka2l1::loader::mif_icon_header);
                svg_stream.write(raw, raw_len);
            } else {
                return false;
            }
        }
    } else if (header.type == ::eka2l1::loader::mif_icon_type_nvg) {
        inside_stream = ::eka2l1::common::ro_buf_stream(
            entry_data.data() + sizeof(::eka2l1::loader::mif_icon_header),
            entry_data.size() - sizeof(::eka2l1::loader::mif_icon_header));
        if (!::eka2l1::loader::convert_nvg_to_svg(inside_stream, svg_stream, nvg_errors)) {
            return false;
        }
    } else {
        return false;
    }

    const std::string svg_text = svg_stream.content();
    if (svg_text.empty()) {
        return false;
    }

    // Symbian often stores raster icons as SVG wrappers around a base64 PNG/JPEG
    // (<image xlink:href="data:...base64,...">). lunasvg is vector-only, so try
    // extracting the embedded bitmap before falling back to vector rendering.
    if (decode_rgba_from_svg_embedded_image(svg_text, rgba, out_w, out_h)) {
        return true;
    }

    std::unique_ptr<lunasvg::Document> document =
        lunasvg::Document::loadFromData(svg_text.data(), svg_text.size());
    if (!document) {
        return false;
    }

    const double src_w = document->width();
    const double src_h = document->height();
    if (src_w <= 0.0 || src_h <= 0.0) {
        return false;
    }

    const double scale = static_cast<double>(ICON_TARGET_MAX_PX) /
        std::max(src_w, src_h);
    out_w = static_cast<std::uint32_t>(src_w * scale + 0.5);
    out_h = static_cast<std::uint32_t>(src_h * scale + 0.5);
    if (out_w == 0) {
        out_w = 1;
    }
    if (out_h == 0) {
        out_h = 1;
    }

    rgba.assign(static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h) * 4, 0);
    lunasvg::Bitmap bitmap(rgba.data(), out_w, out_h, out_w * 4);
    lunasvg::Matrix matrix(scale, 0, 0, scale, 0, 0);
    document->render(bitmap, matrix);
    bitmap.convertToRGBA();
    return true;
}

bool decode_rgba_from_mbm(::eka2l1::fbs_server *fbss, ::eka2l1::io_system *io,
                          const ::eka2l1::apa_app_registry &reg,
                          std::vector<std::uint8_t> &rgba, std::uint32_t &out_w,
                          std::uint32_t &out_h) {
    ::eka2l1::symfile file_route = io->open_file(reg.icon_file_path, READ_MODE | BIN_MODE);
    if (!file_route) {
        return false;
    }

    ::eka2l1::ro_file_stream file_stream(file_route.get());
    ::eka2l1::loader::mbm_file file_mbm(
        reinterpret_cast<::eka2l1::common::ro_stream *>(&file_stream));
    if (!file_mbm.do_read_headers() || file_mbm.sbm_headers.empty()) {
        return false;
    }

    out_w = static_cast<std::uint32_t>(file_mbm.sbm_headers[0].size_pixels.x);
    out_h = static_cast<std::uint32_t>(file_mbm.sbm_headers[0].size_pixels.y);
    rgba.assign(static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h) * 4, 0);

    ::eka2l1::common::wo_buf_stream converted_stream(rgba.data(), rgba.size());
    if (!::eka2l1::epoc::convert_to_rgba8888(fbss, file_mbm, 0, converted_stream)) {
        rgba.clear();
        out_w = out_h = 0;
        return false;
    }
    return true;
}

bool decode_rgba_from_registry(::eka2l1::fbs_server *fbss, ::eka2l1::applist_server *alserv,
                               ::eka2l1::apa_app_registry &reg,
                               std::vector<std::uint8_t> &rgba, std::uint32_t &out_w,
                               std::uint32_t &out_h) {
    const auto icon_pair = alserv->get_icon(reg, 0);
    if (!icon_pair.has_value() || !icon_pair->first) {
        return false;
    }

    ::eka2l1::epoc::bitwise_bitmap *main_bitmap = icon_pair->first;
    out_w = static_cast<std::uint32_t>(main_bitmap->header_.size_pixels.x);
    out_h = static_cast<std::uint32_t>(main_bitmap->header_.size_pixels.y);
    rgba.assign(static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h) * 4, 0);

    ::eka2l1::common::wo_buf_stream main_stream(rgba.data(), rgba.size());
    if (!::eka2l1::epoc::convert_to_rgba8888(fbss, main_bitmap, main_stream)) {
        rgba.clear();
        out_w = out_h = 0;
        return false;
    }

    if (icon_pair->second) {
        std::vector<std::uint8_t> mask_rgba(rgba.size());
        ::eka2l1::common::wo_buf_stream mask_stream(mask_rgba.data(), mask_rgba.size());
        if (::eka2l1::epoc::convert_to_rgba8888(fbss, icon_pair->second, mask_stream, true)) {
            apply_icon_mask_alpha(rgba, out_w, out_h, mask_rgba.data());
        }
    }
    return true;
}

bool decode_app_icon_png(::eka2l1::libretro::core_state &st,
                         ::eka2l1::applist_server *alserv,
                         ::eka2l1::apa_app_registry &reg,
                         std::vector<std::uint8_t> &png_out) {
    png_out.clear();

    if (!st.symsys || !alserv) {
        return false;
    }

    auto *fbss = resolve_fbs_server(st);
    auto *io = st.symsys->get_io_system();
    if (!fbss || !io) {
        return false;
    }

    std::vector<std::uint8_t> rgba;
    std::uint32_t rgba_w = 0;
    std::uint32_t rgba_h = 0;
    bool decoded = false;
    bool from_mif_vector = false;

    if (!reg.icon_file_path.empty()) {
        const std::u16string path_ext = ::eka2l1::common::lowercase_ucs2_string(
            ::eka2l1::path_extension(reg.icon_file_path));
        if (path_ext == u".mif") {
            decoded = decode_rgba_from_mif(io, reg, rgba, rgba_w, rgba_h);
            from_mif_vector = decoded;
        } else if (path_ext == u".mbm") {
            decoded = decode_rgba_from_mbm(fbss, io, reg, rgba, rgba_w, rgba_h);
        }
    }

    if (!decoded) {
        decoded = decode_rgba_from_registry(fbss, alserv, reg, rgba, rgba_w, rgba_h);
    }

    if (!decoded) {
        return false;
    }

    if (from_mif_vector) {
        return encode_rgba_as_png(rgba, rgba_w, rgba_h, png_out);
    }

    return finalize_icon_rgba(std::move(rgba), rgba_w, rgba_h, png_out);
}

// Map the engine's `device_installation_error` onto the public ABI enum so we
// don't leak engine internals.
retro_eka2l1_install_error map_dev_err(::eka2l1::device_installation_error e) {
    switch (e) {
        case ::eka2l1::device_installation_none:                       return RETRO_EKA2L1_INSTALL_OK;
        case ::eka2l1::device_installation_not_exist:                  return RETRO_EKA2L1_INSTALL_NOT_EXIST;
        case ::eka2l1::device_installation_insufficent:                return RETRO_EKA2L1_INSTALL_INSUFFICIENT;
        case ::eka2l1::device_installation_rpkg_corrupt:               return RETRO_EKA2L1_INSTALL_RPKG_CORRUPT;
        case ::eka2l1::device_installation_determine_product_failure:  return RETRO_EKA2L1_INSTALL_DETERMINE_PRODUCT_FAIL;
        case ::eka2l1::device_installation_already_exist:              return RETRO_EKA2L1_INSTALL_ALREADY_EXIST;
        case ::eka2l1::device_installation_general_failure:            return RETRO_EKA2L1_INSTALL_GENERAL_FAILURE;
        case ::eka2l1::device_installation_rom_fail_to_copy:           return RETRO_EKA2L1_INSTALL_ROM_FAIL_TO_COPY;
        case ::eka2l1::device_installation_vpl_file_invalid:           return RETRO_EKA2L1_INSTALL_VPL_FILE_INVALID;
        case ::eka2l1::device_installation_rofs_corrupt:               return RETRO_EKA2L1_INSTALL_ROFS_CORRUPT;
        case ::eka2l1::device_installation_rom_file_corrupt:           return RETRO_EKA2L1_INSTALL_ROM_FILE_CORRUPT;
        case ::eka2l1::device_installation_fpsx_corrupt:               return RETRO_EKA2L1_INSTALL_FPSX_CORRUPT;
    }
    return RETRO_EKA2L1_INSTALL_UNKNOWN;
}

// Lazily-cache the AppList server pointer. The kernel doesn't expose it
// directly, so we ask by-name using the per-version helper.
eka2l1::applist_server *resolve_applist(core_state &st) {
    if (!st.symsys) return nullptr;
    auto *kern = st.symsys->get_kernel_system();
    if (!kern) return nullptr;
    const auto sv_name = eka2l1::get_app_list_server_name_by_epocver(kern->get_epoc_version());
    return reinterpret_cast<eka2l1::applist_server *>(
        kern->get_by_name<eka2l1::service::server>(sv_name));
}

bool refresh_applist_registries(core_state &st, bool force_reload = false) {
    auto *alserv = resolve_applist(st);
    auto *io = st.symsys ? st.symsys->get_io_system() : nullptr;
    if (!alserv || !io) {
        return false;
    }
    if (force_reload) {
        alserv->clear_registries();
    }
    // rescan_registries loads AIF icons via FBS; init() must run first to bind
    // fbsserv. Extension-only install paths call rescan directly and would crash
    // in fbs_server::create_bitmap when fbsserv is still nullptr.
    (void)alserv->get_registerations();
    (void)alserv->rescan_registries(io);
    return true;
}

bool activate_firmware_profile(core_state &st, std::size_t device_index) {
    auto *symsys = st.symsys.get();
    if (!symsys) {
        return false;
    }

    auto *dvc = symsys->get_device_manager();
    if (!dvc || device_index >= dvc->total()) {
        return false;
    }

    const ::eka2l1::device &dev = dvc->get_devices()[device_index];
    if (!symsys->set_device(static_cast<std::uint8_t>(device_index))) {
        return false;
    }

    if (auto *pkgs = symsys->get_packages()) {
        pkgs->reload_registries();
    }

    const bool refreshed = refresh_applist_registries(st, true);
    return refreshed;
}

// `system_apps` filter, identical to launcher.cpp.
constexpr std::uint32_t WARE_APP_UID_START = 0x10300000;
bool is_reg_entry_probably_system_app(const ::eka2l1::apa_app_registry &reg) {
    return ((reg.land_drive == ::drive_z) &&
            (reg.mandatory_info.uid < WARE_APP_UID_START));
}

void normalize_symbian_path_letters_ci(std::string &path) {
    if (path.empty() || !::eka2l1::common::is_platform_case_sensitive()) {
        return;
    }

    for (char &ch : path) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
}

std::u16string ngage_e_aif_path_for_folder(const std::string &folder_name) {
    std::string folder = folder_name;
    normalize_symbian_path_letters_ci(folder);
    return ::eka2l1::add_path(u"E:\\system\\apps\\",
        ::eka2l1::common::utf8_to_ucs2(::eka2l1::add_path(folder, folder + ".aif")));
}

struct install_device_result_cache {
    retro_eka2l1_install_device_result result{};
    std::string firmware_code;
    std::string manufacturer;
    std::string model;
    std::string symbian_platform;
};

struct install_game_result_cache {
    retro_eka2l1_install_game_result result{};
    std::string short_caption;
    std::string long_caption;
    std::string app_path;
    std::vector<std::uint8_t> icon_png;
    std::vector<retro_eka2l1_install_game_package> packages;
    std::vector<std::string> package_names;
    std::vector<std::string> vendor_names;
    std::string compatible_firmware_code;
    std::string compatible_manufacturer;
    std::string compatible_model;
    std::string compatible_symbian_platform;
};

bool is_text_empty(const std::string &s);
bool enrich_ngage_registry_from_mounted_e(::eka2l1::libretro::core_state &st,
                                          ::eka2l1::apa_app_registry &reg);
void finalize_ngage_install_cache_paths(install_game_result_cache &cache);

install_device_result_cache g_install_device_cache;
install_game_result_cache   g_install_game_cache;

void fill_compatible_device_into_install_cache(::eka2l1::libretro::core_state &st,
                                               std::size_t device_index,
                                               install_game_result_cache &cache);

using package_key = std::pair<std::uint32_t, std::int32_t>;

std::set<package_key> collect_removable_package_keys(
        ::eka2l1::manager::packages *pkgs) {
    std::set<package_key> keys;
    if (!pkgs) {
        return keys;
    }
    for (const auto &[uid_key, pkg] : *pkgs) {
        if (!pkg.is_removable) {
            continue;
        }
        keys.insert({pkg.uid, pkg.index});
    }
    return keys;
}

bool path_ends_with_ci(const char *path, const char *suffix) {
    if (!path || !suffix) {
        return false;
    }
    const std::string s(path);
    const std::size_t n = std::strlen(suffix);
    if (s.size() < n) {
        return false;
    }
    for (std::size_t i = 0; i < n; ++i) {
        const char a = static_cast<char>(std::tolower(static_cast<unsigned char>(s[s.size() - n + i])));
        const char b = static_cast<char>(std::tolower(static_cast<unsigned char>(suffix[i])));
        if (a != b) {
            return false;
        }
    }
    return true;
}

bool classify_game_install_path(const char *path, bool &is_ngage_folder) {
    is_ngage_folder = false;
    if (!path || !path[0]) {
        return false;
    }
    if (::eka2l1::common::is_dir(path)) {
        is_ngage_folder = true;
        return true;
    }
    return path_ends_with_ci(path, ".sis") || path_ends_with_ci(path, ".sisx") ||
           path_ends_with_ci(path, ".nge") || path_ends_with_ci(path, ".n-gage") ||
           path_ends_with_ci(path, ".app");
}

enum retro_eka2l1_install_error map_ngage_game_card_err(
    ::eka2l1::ngage_game_card_install_error rc) {
    switch (rc) {
        case ::eka2l1::ngage_game_card_install_success:
            return RETRO_EKA2L1_INSTALL_OK;
        case ::eka2l1::ngage_game_card_no_game_data_folder:
            return RETRO_EKA2L1_INSTALL_NOT_EXIST;
        case ::eka2l1::ngage_game_card_no_game_registeration_info:
        case ::eka2l1::ngage_game_card_registeration_corrupted:
            return RETRO_EKA2L1_INSTALL_INVALID_PACKAGE;
        case ::eka2l1::ngage_game_card_more_than_one_data_folder:
        case ::eka2l1::ngage_game_card_general_error:
        default:
            return RETRO_EKA2L1_INSTALL_GENERAL_FAILURE;
    }
}

void log_ngage_game_card_err(const char *path, ::eka2l1::ngage_game_card_install_error rc) {
    switch (rc) {
        case ::eka2l1::ngage_game_card_no_game_data_folder:
            EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                "[eka2l1-lr] install_game: N-Gage card dump missing system/apps under %s "
                "(folder names matched case-insensitively; check folder depth)\n", path);
            break;
        case ::eka2l1::ngage_game_card_more_than_one_data_folder:
            EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                "[eka2l1-lr] install_game: N-Gage card dump has more than one game folder under "
                "system/apps: %s\n", path);
            break;
        case ::eka2l1::ngage_game_card_no_game_registeration_info:
            EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                "[eka2l1-lr] install_game: N-Gage card dump has no registration .aif under "
                "system/apps/<GameName>/ (stem+extension matched case-insensitively, e.g. "
                "6RBC.aif / 6RBC.AIF / 6RBC.Aif): %s\n", path);
            break;
        case ::eka2l1::ngage_game_card_registeration_corrupted:
            EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                "[eka2l1-lr] install_game: N-Gage card .aif registration is corrupt: %s\n", path);
            break;
        case ::eka2l1::ngage_game_card_general_error:
            EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                "[eka2l1-lr] install_game: N-Gage card install failed (E: drive unavailable — "
                "install N-Gage 1.0 / S60v1 firmware first): %s\n", path);
            break;
        default:
            EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                "[eka2l1-lr] install_game: N-Gage card install failed (rc=%d): %s\n",
                static_cast<int>(rc), path);
            break;
    }
}

void fill_device_entry_from_engine(std::size_t index, const ::eka2l1::device &dvc,
                                   const std::string &storage,
                                   install_device_result_cache &cache) {
    const screen_size_px scr = read_device_default_screen(storage, dvc);
    cache.firmware_code = dvc.firmware_code;
    cache.manufacturer  = dvc.manufacturer;
    cache.model         = dvc.model;

    retro_eka2l1_device_entry &e = cache.result.device;
    e.index         = static_cast<uint32_t>(index);
    e.epoc_version  = static_cast<uint32_t>(dvc.ver);
    e.machine_uid   = dvc.machine_uid;
    e.firmware_code = cache.firmware_code.c_str();
    e.manufacturer  = cache.manufacturer.c_str();
    e.model         = cache.model.c_str();
    apply_symbian_version_to_entry(e, dvc.ver, cache.symbian_platform);
    e.screen_width  = scr.width;
    e.screen_height = scr.height;
}

std::uint32_t find_newest_user_app_uid(::eka2l1::libretro::core_state &st) {
    auto *alserv = resolve_applist(st);
    if (!alserv) {
        return 0;
    }
    std::uint32_t best = 0;
    for (auto &reg : alserv->get_registerations()) {
        if (reg.caps.is_hidden) {
            continue;
        }
        if (reg.land_drive == ::drive_z) {
            continue;
        }
        best = reg.mandatory_info.uid;
    }
    return best;
}

bool device_eligible_for_new_sis_binding(const ::eka2l1::device &dvc) {
    return !is_epocver_eka1(dvc.ver);
}

bool device_eligible_for_old_sis_binding(const ::eka2l1::device &dvc) {
    return is_epocver_eka1(dvc.ver);
}

enum class sis_install_generation {
    eka1_old_sis,
    eka2_new_sis,
};

bool device_matches_sis_install_generation(const ::eka2l1::device &dvc,
                                           sis_install_generation generation) {
    switch (generation) {
    case sis_install_generation::eka1_old_sis:
        return device_eligible_for_old_sis_binding(dvc);
    case sis_install_generation::eka2_new_sis:
        return device_eligible_for_new_sis_binding(dvc);
    }
    return false;
}

sis_install_generation infer_sis_install_generation(
        ::eka2l1::manager::packages *pkgs,
        const std::vector<package_key> *package_keys,
        std::uint32_t app_uid) {
    if (pkgs && package_keys) {
        for (const package_key &key : *package_keys) {
            auto *obj = pkgs->package(static_cast<::eka2l1::manager::uid>(key.first), key.second);
            if (!obj) {
                continue;
            }
            if (obj->uid != app_uid) {
                return sis_install_generation::eka1_old_sis;
            }
        }
    }
    return sis_install_generation::eka2_new_sis;
}

const char *sis_generation_label(sis_install_generation generation) {
    switch (generation) {
    case sis_install_generation::eka1_old_sis:
        return "eka1_old_sis";
    case sis_install_generation::eka2_new_sis:
        return "eka2_new_sis";
    }
    return "unknown";
}

void sync_install_cache_app_string_fields(install_game_result_cache &cache,
                                          std::uint32_t uid) {
    retro_eka2l1_app_entry &e = cache.result.app;
    if (uid != 0) {
        e.uid = uid;
    }
    e.short_caption = cache.short_caption.empty() ? nullptr : cache.short_caption.c_str();
    e.long_caption  = cache.long_caption.empty() ? nullptr : cache.long_caption.c_str();
    e.app_path      = cache.app_path.empty() ? nullptr : cache.app_path.c_str();
    if (!cache.icon_png.empty()) {
        e.icon_file      = cache.icon_png.data();
        e.icon_file_size = cache.icon_png.size();
    } else {
        e.icon_file      = nullptr;
        e.icon_file_size = 0;
    }
}

// c_str() into vector<string> dangles on realloc (SSO lives inside the string
// object). Always snapshot pointers after the backing vectors are stable.
void rebase_package_string_pointers(
        std::vector<retro_eka2l1_install_game_package> &packages,
        const std::vector<std::string> &package_names,
        const std::vector<std::string> &vendor_names) {
    const std::size_t n = packages.size();
    if (package_names.size() != n || vendor_names.size() != n) {
        for (retro_eka2l1_install_game_package &pkg : packages) {
            pkg.package_name = nullptr;
            pkg.vendor_name = nullptr;
        }
        return;
    }
    for (std::size_t i = 0; i < n; ++i) {
        packages[i].package_name =
            package_names[i].empty() ? nullptr : package_names[i].c_str();
        packages[i].vendor_name =
            vendor_names[i].empty() ? nullptr : vendor_names[i].c_str();
    }
}

void rebase_device_entry_string_pointers(retro_eka2l1_device_entry &entry,
                                         const std::string &firmware_code,
                                         const std::string &manufacturer,
                                         const std::string &model,
                                         const std::string &symbian_platform) {
    entry.firmware_code = firmware_code.empty() ? nullptr : firmware_code.c_str();
    entry.manufacturer = manufacturer.empty() ? nullptr : manufacturer.c_str();
    entry.model = model.empty() ? nullptr : model.c_str();
    entry.symbian_platform = symbian_platform.empty() ? nullptr : symbian_platform.c_str();
}

void finalize_install_cache_pointers(install_game_result_cache &cache) {
    sync_install_cache_app_string_fields(cache, cache.result.app.uid);
    rebase_package_string_pointers(cache.packages, cache.package_names, cache.vendor_names);
    rebase_device_entry_string_pointers(cache.result.app.compatible_device,
        cache.compatible_firmware_code, cache.compatible_manufacturer,
        cache.compatible_model, cache.compatible_symbian_platform);
    cache.result.packages = cache.packages.empty() ? nullptr : cache.packages.data();
    cache.result.package_count = static_cast<uint32_t>(cache.packages.size());
}

void copy_install_game_result(retro_eka2l1_install_game_result *out) {
    finalize_install_cache_pointers(g_install_game_cache);
    if (out) {
        *out = g_install_game_cache.result;
    }
}

bool has_firmware_matching_sis_type(const std::vector<::eka2l1::device> &devices, bool is_new_sis) {
    for (const auto &dvc : devices) {
        if (is_new_sis ? device_eligible_for_new_sis_binding(dvc)
                       : device_eligible_for_old_sis_binding(dvc)) {
            return true;
        }
    }
    return false;
}

void restore_saved_device_index(::eka2l1::system *symsys, std::uint8_t saved_device,
                                std::size_t device_count) {
    if (symsys && saved_device < device_count) {
        symsys->set_device(saved_device);
    }
}

std::u16string normalize_symbian_path_for_match(std::u16string path) {
    if (path.empty()) {
        return path;
    }
    path = ::eka2l1::common::lowercase_ucs2_string(path);
    if (path[0] == u'!') {
        path[0] = u'e';
    }
    for (char16_t &ch : path) {
        if (ch == u'/') {
            ch = u'\\';
        }
    }
    while (!path.empty()) {
        const char16_t last = path.back();
        if (last == u'\\' || last == u'/') {
            path.pop_back();
        } else {
            break;
        }
    }
    return path;
}

bool ends_with_ucs2_ci(const std::u16string &value, const char16_t *suffix);

std::optional<epocver> get_active_device_epocver(::eka2l1::libretro::core_state &st) {
    auto *symsys = st.symsys.get();
    if (!symsys) {
        return std::nullopt;
    }

    auto *dvc = symsys->get_device_manager();
    if (!dvc || dvc->total() == 0) {
        return std::nullopt;
    }

    const std::int32_t active = dvc->get_current_index();
    if (active < 0 || static_cast<std::size_t>(active) >= dvc->total()) {
        return std::nullopt;
    }

    return dvc->get_devices()[static_cast<std::size_t>(active)].ver;
}

bool active_device_uses_short_native_app_paths(::eka2l1::libretro::core_state &st) {
    const std::optional<epocver> ver = get_active_device_epocver(st);
    return ver && *ver >= epocver::epoc95;
}

bool is_eka2_short_native_executable_path(const std::u16string &path) {
    const std::u16string norm = normalize_symbian_path_for_match(path);
    if (norm.size() < 5) {
        return false;
    }

    const std::size_t colon = norm.find(u':');
    if (colon != 1 || colon + 2 >= norm.size() || norm[colon + 1] != u'\\') {
        return false;
    }

    if (norm.find(u'\\', colon + 2) != std::u16string::npos) {
        return false;
    }

    return ends_with_ucs2_ci(norm, u".exe") || ends_with_ucs2_ci(norm, u".dll");
}

std::u16string expand_eka2_short_native_executable_path(const std::u16string &path) {
    if (!is_eka2_short_native_executable_path(path)) {
        return path;
    }

    const std::u16string norm = normalize_symbian_path_for_match(path);
    const char16_t drive = norm[0];
    const std::u16string filename = norm.substr(3);
    return std::u16string(1, drive) + u":\\system\\programs\\" + filename;
}

bool symbian_path_filenames_equal_ci(const std::u16string &lhs, const std::u16string &rhs) {
    const std::u16string a =
        ::eka2l1::common::lowercase_ucs2_string(::eka2l1::filename(lhs, true));
    const std::u16string b =
        ::eka2l1::common::lowercase_ucs2_string(::eka2l1::filename(rhs, true));
    return !a.empty() && a == b;
}

bool symbian_path_drives_equal_ci(const std::u16string &lhs, const std::u16string &rhs) {
    if (lhs.size() < 2 || rhs.size() < 2) {
        return false;
    }
    if (lhs[1] != u':' || rhs[1] != u':') {
        return false;
    }
    const char16_t a = static_cast<char16_t>(
        std::tolower(static_cast<unsigned char>(lhs[0])));
    const char16_t b = static_cast<char16_t>(
        std::tolower(static_cast<unsigned char>(rhs[0])));
    return a == b;
}

std::u16string resolve_app_path_for_display(::eka2l1::libretro::core_state &st,
                                            const std::u16string &path) {
    if (active_device_uses_short_native_app_paths(st) &&
        is_eka2_short_native_executable_path(path)) {
        return expand_eka2_short_native_executable_path(path);
    }
    return path;
}

void collect_old_sis_file_records(const ::eka2l1::loader::sis_old_block &block,
                                  std::vector<const ::eka2l1::loader::sis_old_file *> &files) {
    const auto scan_records =
        [&](const std::vector<std::unique_ptr<::eka2l1::loader::sis_old_file_record>> &records) {
            for (const auto &rec : records) {
                if (!rec) {
                    continue;
                }
                switch (rec->file_record_type) {
                case ::eka2l1::loader::file_record_type_simple_file:
                case ::eka2l1::loader::file_record_type_multiple_lang_file:
                    files.push_back(static_cast<const ::eka2l1::loader::sis_old_file *>(rec.get()));
                    break;
                case ::eka2l1::loader::file_record_type_block:
                    collect_old_sis_file_records(
                        static_cast<const ::eka2l1::loader::sis_old_block &>(*rec), files);
                    break;
                default:
                    break;
                }
            }
        };

    scan_records(block.true_commands);
    scan_records(block.false_commands);
}

bool ends_with_ucs2_ci(const std::u16string &value, const char16_t *suffix) {
    if (!suffix) {
        return false;
    }
    const std::u16string lower = ::eka2l1::common::lowercase_ucs2_string(value);
    const std::u16string suffix_lower =
        ::eka2l1::common::lowercase_ucs2_string(std::u16string(suffix));
    if (lower.size() < suffix_lower.size()) {
        return false;
    }
    return lower.compare(lower.size() - suffix_lower.size(), suffix_lower.size(), suffix_lower) == 0;
}

std::u16string extract_old_sis_launch_hint(const ::eka2l1::loader::sis_old &sold) {
    std::vector<const ::eka2l1::loader::sis_old_file *> files;
    collect_old_sis_file_records(sold.root_block, files);

    const ::eka2l1::loader::sis_old_file *best_app = nullptr;
    const ::eka2l1::loader::sis_old_file *best_exe = nullptr;
    for (const ::eka2l1::loader::sis_old_file *file : files) {
        if (!file || file->dest.empty()) {
            continue;
        }
        if (ends_with_ucs2_ci(file->dest, u".app")) {
            best_app = file;
            break;
        }
        if (file->file_type == static_cast<std::uint32_t>(::eka2l1::loader::sis_old_file_type::run) ||
            ends_with_ucs2_ci(file->dest, u".exe")) {
            best_exe = file;
        }
    }

    const ::eka2l1::loader::sis_old_file *pick = best_app ? best_app : best_exe;
    if (!pick) {
        return {};
    }

    std::u16string hint = pick->dest;
    if (!hint.empty() && hint[0] == u'!') {
        hint[0] = u'e';
    }
    return hint;
}

// Mirror `extract_old_sis_launch_hint` using persisted package file targets.
std::u16string extract_launch_hint_from_package(const ::eka2l1::package::object &pkg) {
    const ::eka2l1::package::file_description *best_app = nullptr;
    const ::eka2l1::package::file_description *best_programs_exe = nullptr;
    const ::eka2l1::package::file_description *best_exe = nullptr;

    for (const auto &desc : pkg.file_descriptions) {
        if (desc.target.empty()) {
            continue;
        }
        if (ends_with_ucs2_ci(desc.target, u".app")) {
            best_app = &desc;
            break;
        }
        if (!ends_with_ucs2_ci(desc.target, u".exe")) {
            continue;
        }

        const std::u16string lower =
            ::eka2l1::common::lowercase_ucs2_string(desc.target);
        if (lower.find(u"\\system\\programs\\") != std::u16string::npos) {
            if (!best_programs_exe) {
                best_programs_exe = &desc;
            }
            continue;
        }
        if (!best_exe) {
            best_exe = &desc;
        }
    }

    const ::eka2l1::package::file_description *pick = best_app ? best_app
        : (best_programs_exe ? best_programs_exe : best_exe);
    if (!pick) {
        return {};
    }

    std::u16string hint = pick->target;
    if (!hint.empty() && hint[0] == u'!') {
        hint[0] = u'e';
    }
    return hint;
}

bool parse_old_sis_install_identity(const std::string &path, std::uint32_t &package_uid,
                                    std::u16string &launch_hint) {
    package_uid = 0;
    launch_hint.clear();

    const std::optional<::eka2l1::loader::sis_old> sold = ::eka2l1::loader::parse_sis_old(path);
    if (!sold) {
        return false;
    }

    package_uid = sold->header.uid1;
    launch_hint = extract_old_sis_launch_hint(*sold);
    return package_uid != 0;
}

bool fill_app_entry_for_uid(::eka2l1::libretro::core_state &st, std::uint32_t uid,
                            install_game_result_cache &cache, bool decode_icon = true) {
    auto *alserv = resolve_applist(st);
    if (!alserv) {
        return false;
    }
    auto *reg = alserv->get_registration(uid);
    if (!reg) {
        return false;
    }

    cache.short_caption = ::eka2l1::common::ucs2_to_utf8(
        reg->mandatory_info.short_caption.to_std_string(nullptr));
    cache.long_caption = ::eka2l1::common::ucs2_to_utf8(
        reg->mandatory_info.long_caption.to_std_string(nullptr));
    if (cache.short_caption.empty() && !cache.long_caption.empty()) {
        cache.short_caption = cache.long_caption;
    } else if (cache.long_caption.empty() && !cache.short_caption.empty()) {
        cache.long_caption = cache.short_caption;
    }
    cache.app_path = ::eka2l1::common::ucs2_to_utf8(resolve_app_path_for_display(st,
        reg->mandatory_info.app_path.to_std_string(nullptr)));
    cache.icon_png.clear();
    if (decode_icon) {
        decode_app_icon_png(st, alserv, *reg, cache.icon_png);
    }

    retro_eka2l1_app_entry &e = cache.result.app;
    e.uid           = reg->mandatory_info.uid;
    e.short_caption = cache.short_caption.c_str();
    e.long_caption  = cache.long_caption.c_str();
    e.app_path      = cache.app_path.c_str();
    if (!cache.icon_png.empty()) {
        e.icon_file      = cache.icon_png.data();
        e.icon_file_size = cache.icon_png.size();
    } else {
        e.icon_file      = nullptr;
        e.icon_file_size = 0;
    }
    e.drive_letter  = static_cast<char>('a' + static_cast<int>(reg->land_drive));
    e.is_system_app = is_reg_entry_probably_system_app(*reg);
    e.is_hidden     = reg->caps.is_hidden;
    e.is_user_installed = false;
    return true;
}

bool try_fill_captions_from_package_keys(::eka2l1::manager::packages *pkgs,
                                         const std::vector<package_key> &package_keys,
                                         install_game_result_cache &cache,
                                         const char *context_label) {
    if (!pkgs) {
        return false;
    }

    for (const package_key &key : package_keys) {
        auto *obj = pkgs->package(static_cast<::eka2l1::manager::uid>(key.first), key.second);
        if (!obj) {
            continue;
        }
        const std::string name = ::eka2l1::common::ucs2_to_utf8(obj->package_name);
        if (is_text_empty(name)) {
            continue;
        }
        cache.short_caption = name;
        cache.long_caption  = name;
        sync_install_cache_app_string_fields(cache, cache.result.app.uid);
        return true;
    }
    return false;
}

// Same firmware sweep as bind_old_sis_install_result / bind_new_sis_install_result:
// walk every SIS-eligible profile until AppList yields captions. Unlike bind_*, we
// keep the query firmware's app_path/icon when already known.
bool resolve_app_captions_via_sis_firmware_traversal(
        ::eka2l1::libretro::core_state &st,
        std::uint32_t app_uid,
        sis_install_generation generation,
        std::size_t query_device_index,
        install_game_result_cache &cache) {
    if (!is_text_empty(cache.short_caption) && !is_text_empty(cache.long_caption)) {
        return true;
    }

    auto *symsys = st.symsys.get();
    if (!symsys) {
        return false;
    }

    auto *dvc = symsys->get_device_manager();
    if (!dvc || dvc->total() == 0) {
        return false;
    }

    const std::string query_app_path = cache.app_path;
    std::vector<std::uint8_t> query_icon = cache.icon_png;

    const auto &devices = dvc->get_devices();
    const std::size_t device_count = devices.size();
    bool enriched = false;
    std::size_t eligible_count = 0;
    std::size_t tried_count = 0;

    for (std::size_t i = 0; i < device_count; ++i) {
        if (!device_matches_sis_install_generation(devices[i], generation)) {
            continue;
        }
        ++eligible_count;

        if (!activate_firmware_profile(st, i)) {
            continue;
        }
        ++tried_count;

        install_game_result_cache peer{};
        if (!fill_app_entry_for_uid(st, app_uid, peer, query_icon.empty())) {
            continue;
        }
        
        if (is_text_empty(peer.short_caption) && is_text_empty(peer.long_caption)) {
            continue;
        }

        cache.short_caption = peer.short_caption;
        cache.long_caption  = peer.long_caption;
        if (cache.short_caption.empty() && !cache.long_caption.empty()) {
            cache.short_caption = cache.long_caption;
        } else if (cache.long_caption.empty() && !cache.short_caption.empty()) {
            cache.long_caption = cache.short_caption;
        }
        if (cache.icon_png.empty() && !peer.icon_png.empty()) {
            cache.icon_png = std::move(peer.icon_png);
        }
        enriched = true;
        break;
    }

    if (query_device_index < device_count) {
        activate_firmware_profile(st, query_device_index);
    }

    if (!query_app_path.empty()) {
        cache.app_path = query_app_path;
    }
    if (!query_icon.empty()) {
        cache.icon_png = std::move(query_icon);
    }

    if (enriched) {
        sync_install_cache_app_string_fields(cache, app_uid);
    }

    return enriched;
}

bool fill_captions_from_bound_packages(::eka2l1::libretro::core_state &st,
                                       ::eka2l1::manager::packages *pkgs,
                                       const std::vector<package_key> &package_keys,
                                       sis_install_generation generation,
                                       std::size_t query_device_index,
                                       install_game_result_cache &cache) {
    if (!is_text_empty(cache.short_caption) && !is_text_empty(cache.long_caption)) {
        return false;
    }

    if (try_fill_captions_from_package_keys(pkgs, package_keys, cache, "query_firmware")) {
        return true;
    }

    auto *symsys = st.symsys.get();
    if (!symsys) {
        return false;
    }

    auto *dvc = symsys->get_device_manager();
    if (!dvc || dvc->total() == 0) {
        return false;
    }

    const auto &devices = dvc->get_devices();
    const std::size_t device_count = devices.size();
    for (std::size_t i = 0; i < device_count; ++i) {
        if (i == query_device_index) {
            continue;
        }
        if (!device_matches_sis_install_generation(devices[i], generation)) {
            continue;
        }
        if (!activate_firmware_profile(st, i)) {
            continue;
        }

        auto *peer_pkgs = symsys->get_packages();
        if (try_fill_captions_from_package_keys(peer_pkgs, package_keys, cache,
                "peer_firmware")) {
            if (query_device_index < device_count) {
                activate_firmware_profile(st, query_device_index);
            }
            return true;
        }
    }

    if (query_device_index < device_count) {
        activate_firmware_profile(st, query_device_index);
    }
    return false;
}

void apply_slot_package_name_caption_fallback(game_slot_cache &slot) {
    if (!is_text_empty(slot.short_caption) || !is_text_empty(slot.long_caption)) {
        return;
    }
    for (const std::string &name : slot.package_names) {
        if (!is_text_empty(name)) {
            slot.short_caption = name;
            slot.long_caption  = name;
            return;
        }
    }
}

bool fill_app_stub_from_package(::eka2l1::manager::packages *pkgs, std::uint32_t uid,
                                install_game_result_cache &cache) {
    if (!pkgs) {
        return false;
    }

    ::eka2l1::package::object *obj = nullptr;
    for (auto ite = pkgs->begin(); ite != pkgs->end(); ++ite) {
        if (ite->second.uid == uid && ite->second.is_removable) {
            obj = &ite->second;
            if (ite->second.index == 0) {
                break;
            }
        }
    }
    if (!obj) {
        return false;
    }

    const std::string pkg_name = ::eka2l1::common::ucs2_to_utf8(obj->package_name);
    cache.short_caption = pkg_name;
    cache.long_caption  = pkg_name;
    cache.app_path.clear();
    cache.icon_png.clear();

    retro_eka2l1_app_entry &e = cache.result.app;
    e.uid           = uid;
    e.short_caption = cache.short_caption.c_str();
    e.long_caption  = cache.long_caption.c_str();
    e.app_path      = "";
    e.icon_file     = nullptr;
    e.icon_file_size = 0;
    e.drive_letter  = static_cast<char>('a' + static_cast<int>(::drive_e));
    e.is_system_app = false;
    e.is_hidden     = false;
    e.is_user_installed = true;
    return true;
}

bool fill_app_entry_from_registry(::eka2l1::libretro::core_state &st,
                                  ::eka2l1::apa_app_registry &reg,
                                  install_game_result_cache &cache) {
    if (reg.mandatory_info.uid == 0) {
        return false;
    }

    cache.short_caption = ::eka2l1::common::ucs2_to_utf8(
        reg.mandatory_info.short_caption.to_std_string(nullptr));
    cache.long_caption = ::eka2l1::common::ucs2_to_utf8(
        reg.mandatory_info.long_caption.to_std_string(nullptr));
    if (cache.short_caption.empty() && !cache.long_caption.empty()) {
        cache.short_caption = cache.long_caption;
    } else if (cache.long_caption.empty() && !cache.short_caption.empty()) {
        cache.long_caption = cache.short_caption;
    }
    cache.app_path = ::eka2l1::common::ucs2_to_utf8(resolve_app_path_for_display(st,
        reg.mandatory_info.app_path.to_std_string(nullptr)));
    cache.icon_png.clear();

    if (auto *alserv = resolve_applist(st)) {
        decode_app_icon_png(st, alserv, reg, cache.icon_png);
    }

    retro_eka2l1_app_entry &e = cache.result.app;
    e.uid           = reg.mandatory_info.uid;
    e.short_caption = cache.short_caption.c_str();
    e.long_caption  = cache.long_caption.c_str();
    e.app_path      = cache.app_path.c_str();
    if (!cache.icon_png.empty()) {
        e.icon_file      = cache.icon_png.data();
        e.icon_file_size = cache.icon_png.size();
    } else {
        e.icon_file      = nullptr;
        e.icon_file_size = 0;
    }
    e.drive_letter  = static_cast<char>('a' + static_cast<int>(reg.land_drive));
    e.is_system_app = is_reg_entry_probably_system_app(reg);
    e.is_hidden     = reg.caps.is_hidden;
    e.is_user_installed = true;
    return true;
}

bool bind_ngage_card_install_result(::eka2l1::libretro::core_state &st,
                                    install_game_result_cache &cache,
                                    const ::eka2l1::apa_app_registry *install_reg = nullptr) {
    auto *symsys = st.symsys.get();
    if (!symsys || !st.config) {
        return false;
    }

    refresh_applist_registries(st);

    ::eka2l1::apa_app_registry registry;
    bool have_registry = false;
    if (install_reg && install_reg->mandatory_info.uid != 0) {
        registry = *install_reg;
        have_registry = true;
    } else if (symsys->get_ngage_game_info_mounted(registry)) {
        have_registry = true;
    }

    if (!have_registry) {
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr] install_game: N-Gage card copied but mounted E: game "
            "metadata could not be read\n");
        return false;
    }

    const std::uint32_t uid = registry.mandatory_info.uid;
    if (uid == 0) {
        return false;
    }

    if (!fill_app_entry_for_uid(st, uid, cache) ||
        (is_text_empty(cache.short_caption) && is_text_empty(cache.long_caption))) {
        enrich_ngage_registry_from_mounted_e(st, registry);
        if (!fill_app_entry_from_registry(st, registry, cache)) {
            if (is_text_empty(cache.short_caption) && is_text_empty(cache.long_caption)) {
                return false;
            }
        }
    }
    cache.result.app.is_user_installed = true;
    finalize_ngage_install_cache_paths(cache);

    const std::size_t device_index = static_cast<std::size_t>(st.config->device);
    fill_compatible_device_into_install_cache(st, device_index, cache);

    cache.packages.clear();
    cache.package_names.clear();
    cache.vendor_names.clear();
    cache.result.packages      = nullptr;
    cache.result.package_count = 0;
    cache.result.error         = RETRO_EKA2L1_INSTALL_OK;

    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] install_game: N-Gage card ready uid=0x%08X app_path=%s\n",
        uid,
        cache.app_path.empty() ? "(none)" : cache.app_path.c_str());
    return true;
}

bool fill_app_entry_for_uid_across_devices(::eka2l1::libretro::core_state &st,
                                           std::uint32_t uid,
                                           install_game_result_cache &cache,
                                           sis_install_generation generation) {
    auto *symsys = st.symsys.get();
    if (!symsys) {
        return false;
    }

    auto *dvc = symsys->get_device_manager();
    if (!dvc || dvc->total() == 0) {
        return false;
    }

    const std::int32_t query_device = dvc->get_current_index();
    if (query_device < 0) {
        return false;
    }

    const std::size_t device_count = dvc->total();
    bool found = false;

    for (std::size_t i = 0; i < device_count; ++i) {
        if (static_cast<std::int32_t>(i) == query_device) {
            continue;
        }

        const ::eka2l1::device &dev = dvc->get_devices()[i];
        if (!device_matches_sis_install_generation(dev, generation)) {
            continue;
        }

        if (!activate_firmware_profile(st, i)) {
            continue;
        }

        install_game_result_cache peer{};
        if (!fill_app_entry_for_uid(st, uid, peer, !found || cache.icon_png.empty())) {
            continue;
        }

        if (!found) {
            cache = std::move(peer);
            found = true;
            continue;
        }

        if ((is_text_empty(cache.short_caption) && is_text_empty(cache.long_caption)) &&
            (!is_text_empty(peer.short_caption) || !is_text_empty(peer.long_caption))) {
            cache.short_caption = peer.short_caption;
            cache.long_caption  = peer.long_caption;
        } else if (is_text_empty(cache.short_caption) && !is_text_empty(peer.short_caption)) {
            cache.short_caption = peer.short_caption;
        } else if (is_text_empty(cache.long_caption) && !is_text_empty(peer.long_caption)) {
            cache.long_caption = peer.long_caption;
        }
        if (cache.icon_png.empty() && !peer.icon_png.empty()) {
            cache.icon_png = std::move(peer.icon_png);
        }
        if (is_text_empty(cache.app_path) && !is_text_empty(peer.app_path)) {
            cache.app_path = peer.app_path;
        }
    }

    if (static_cast<std::size_t>(query_device) < device_count) {
        activate_firmware_profile(st, static_cast<std::size_t>(query_device));
    }

    if (!found) {
        return false;
    }

    sync_install_cache_app_string_fields(cache, uid);
    return true;
}

bool fill_user_game_app_metadata(::eka2l1::libretro::core_state &st,
                                 ::eka2l1::manager::packages *pkgs,
                                 std::uint32_t app_uid,
                                 const std::vector<package_key> &package_keys,
                                 std::size_t query_device_index,
                                 install_game_result_cache &cache) {
    const sis_install_generation generation =
        infer_sis_install_generation(pkgs, &package_keys, app_uid);

    const bool have_reg = fill_app_entry_for_uid(st, app_uid, cache);
    if (!have_reg) {
        if (!fill_app_entry_for_uid_across_devices(st, app_uid, cache, generation)) {
            return false;
        }
    }

    if (is_text_empty(cache.short_caption) && is_text_empty(cache.long_caption)) {
        resolve_app_captions_via_sis_firmware_traversal(st, app_uid, generation,
            query_device_index, cache);
    } else {
    }

    if (is_text_empty(cache.short_caption) && is_text_empty(cache.long_caption)) {
        fill_captions_from_bound_packages(st, pkgs, package_keys, generation,
            query_device_index, cache);
    }

    sync_install_cache_app_string_fields(cache, app_uid);

    if (is_text_empty(cache.app_path)) {
        return false;
    }
    return true;
}

std::set<package_key> diff_new_package_keys(const std::set<package_key> &before,
                                            ::eka2l1::manager::packages *pkgs);

void fill_install_packages_for_keys(::eka2l1::manager::packages *pkgs,
                                    const std::vector<package_key> &keys,
                                    install_game_result_cache &cache);

void fill_install_game_packages(const std::set<package_key> &before,
                                ::eka2l1::manager::packages *pkgs,
                                install_game_result_cache &cache) {
    const std::set<package_key> added = diff_new_package_keys(before, pkgs);
    fill_install_packages_for_keys(pkgs, {added.begin(), added.end()}, cache);
}

void fill_install_packages_for_keys(::eka2l1::manager::packages *pkgs,
                                    const std::vector<package_key> &keys,
                                    install_game_result_cache &cache) {
    cache.packages.clear();
    cache.package_names.clear();
    cache.vendor_names.clear();
    if (!pkgs) {
        cache.result.packages      = nullptr;
        cache.result.package_count = 0;
        return;
    }

    cache.package_names.reserve(keys.size());
    cache.vendor_names.reserve(keys.size());
    cache.packages.reserve(keys.size());
    for (const package_key &key : keys) {
        auto *obj = pkgs->package(static_cast<::eka2l1::manager::uid>(key.first), key.second);
        if (!obj || !obj->is_removable) {
            continue;
        }
        cache.package_names.push_back(::eka2l1::common::ucs2_to_utf8(obj->package_name));
        cache.vendor_names.push_back(::eka2l1::common::ucs2_to_utf8(obj->vendor_name));

        retro_eka2l1_install_game_package p{};
        p.uid   = obj->uid;
        p.index = obj->index;
        cache.packages.push_back(p);
    }

    rebase_package_string_pointers(cache.packages, cache.package_names, cache.vendor_names);
    cache.result.packages      = cache.packages.empty() ? nullptr : cache.packages.data();
    cache.result.package_count = static_cast<uint32_t>(cache.packages.size());
}

bool fill_installed_device_result(::eka2l1::libretro::core_state &st,
                                  std::size_t prev_device_count,
                                  const std::string *match_firmware_code) {
    auto *mngr = st.symsys ? st.symsys->get_device_manager() : nullptr;
    if (!mngr) {
        return false;
    }

    const std::string &storage =
        (st.config && !st.config->storage.empty())
            ? st.config->storage
            : ::eka2l1::libretro::resolve_storage_dir(st.system_dir, st.save_dir);

    auto &devs = mngr->get_devices();
    if (devs.empty()) {
        return false;
    }

    std::size_t pick = devs.size() - 1;
    if (match_firmware_code && !match_firmware_code->empty()) {
        for (std::size_t i = 0; i < devs.size(); ++i) {
            if (::eka2l1::common::lowercase_string(devs[i].firmware_code) ==
                ::eka2l1::common::lowercase_string(*match_firmware_code)) {
                pick = i;
                break;
            }
        }
    } else if (devs.size() > prev_device_count && prev_device_count > 0) {
        pick = devs.size() - 1;
    } else if (devs.size() == prev_device_count && prev_device_count > 0) {
        pick = devs.size() - 1;
    }

    fill_device_entry_from_engine(pick, devs[pick], storage, g_install_device_cache);
    return true;
}

bool is_text_empty(const std::string &s) {
    for (unsigned char c : s) {
        if (c != '\0' && !std::isspace(c)) {
            return false;
        }
    }
    return true;
}

bool enrich_ngage_registry_from_mounted_e(::eka2l1::libretro::core_state &st,
                                          ::eka2l1::apa_app_registry &reg) {
    auto *symsys = st.symsys.get();
    if (!symsys) {
        return false;
    }

    auto *io = symsys->get_io_system();
    if (!io) {
        return false;
    }

    std::string folder_name;
    const std::string app_path_utf8 = ::eka2l1::common::ucs2_to_utf8(
        reg.mandatory_info.app_path.to_std_string(nullptr));
    if (!app_path_utf8.empty()) {
        folder_name = ::eka2l1::filename(::eka2l1::file_directory(app_path_utf8));
    }

    if (folder_name.empty()) {
        ::eka2l1::apa_app_registry mounted;
        if (!symsys->get_ngage_game_info_mounted(mounted)) {
            return false;
        }
        reg = mounted;
        const std::string mounted_app_path = ::eka2l1::common::ucs2_to_utf8(
            reg.mandatory_info.app_path.to_std_string(nullptr));
        folder_name = ::eka2l1::filename(::eka2l1::file_directory(mounted_app_path));
    }

    if (folder_name.empty()) {
        return false;
    }

    normalize_symbian_path_letters_ci(folder_name);

    const std::u16string aif_path = ngage_e_aif_path_for_folder(folder_name);
    reg.land_drive = ::drive_e;
    reg.rsc_path = aif_path;
    reg.mandatory_info.app_path = ::eka2l1::replace_extension(aif_path, u".app");

    ::eka2l1::symfile aif_file = io->open_file(aif_path, READ_MODE | BIN_MODE);
    if (!aif_file) {
        return reg.mandatory_info.uid != 0;
    }

    ::eka2l1::ro_file_stream aif_stream(aif_file.get());
    if (!aif_stream.valid()) {
        return reg.mandatory_info.uid != 0;
    }

    auto *kern = symsys->get_kernel_system();
    const language lang = kern ? kern->get_current_language() : language::en;

    (void)::eka2l1::read_registeration_info_aif(
        reinterpret_cast<::eka2l1::common::ro_stream *>(&aif_stream), reg, ::drive_e, lang);

    if (reg.mandatory_info.short_caption.get_length() == 0) {
        const std::u16string caption_to_use =
            ::eka2l1::replace_extension(::eka2l1::filename(aif_path, true), u"");
        reg.mandatory_info.short_caption.assign(nullptr, caption_to_use);
        reg.mandatory_info.long_caption.assign(nullptr, caption_to_use);
    }

    aif_file->seek(0, file_seek_mode::beg);
    if (auto *fbss = resolve_fbs_server(st)) {
        reg.app_icons.clear();
        (void)::eka2l1::read_icon_data_aif(
            reinterpret_cast<::eka2l1::common::ro_stream *>(&aif_stream), fbss, reg.app_icons, 0);
    }

    std::u16string caption_file_path =
        ::eka2l1::replace_extension(aif_path, u"") + u"_caption.rsc";
    caption_file_path =
        ::eka2l1::utils::get_nearest_lang_file(io, caption_file_path, lang, ::drive_e);

    if (::eka2l1::symfile caption_file = io->open_file(caption_file_path, READ_MODE | BIN_MODE)) {
        ::eka2l1::ro_file_stream caption_stream(caption_file.get());
        if (caption_stream.valid()) {
            (void)::eka2l1::read_caption_data_oldarch(
                reinterpret_cast<::eka2l1::common::ro_stream *>(&caption_stream), reg);
        }
    }

    return reg.mandatory_info.uid != 0;
}

void finalize_ngage_install_cache_paths(install_game_result_cache &cache) {
    normalize_symbian_path_letters_ci(cache.app_path);
    cache.result.app.app_path = cache.app_path.empty() ? "" : cache.app_path.c_str();
    if (!cache.app_path.empty()) {
        const char drive = cache.app_path[0];
        if (drive >= 'a' && drive <= 'z') {
            cache.result.app.drive_letter = drive;
        }
    }
}

std::u16string symbian_install_root_key(const std::u16string &path) {
    if (path.empty()) {
        return {};
    }

    std::u16string normalized = ::eka2l1::common::lowercase_ucs2_string(path);
    std::u16string dir = ::eka2l1::file_directory(normalized, true);
    if (dir.empty()) {
        dir = normalized;
    }

    while (!dir.empty()) {
        const char16_t last = dir.back();
        if (last == u'\\' || last == u'/') {
            dir.pop_back();
        } else {
            break;
        }
    }

    return dir;
}

// Reject shared/shallow install roots (e.g. `e:\system\apps`) that would match
// every game under E:\system\apps\<name>\ when doing prefix overlap.
bool symbian_install_root_key_is_specific_enough(const std::u16string &path_or_root) {
    const std::u16string root = symbian_install_root_key(path_or_root);
    if (root.empty()) {
        return false;
    }

    const std::u16string lower = ::eka2l1::common::lowercase_ucs2_string(root);
    static const char16_t *const apps_marker = u"\\system\\apps\\";
    const std::size_t pos = lower.find(apps_marker);
    if (pos == std::u16string::npos) {
        return false;
    }

    const std::size_t after = pos + std::char_traits<char16_t>::length(apps_marker);
    if (after >= lower.size()) {
        return false;
    }

    const std::size_t next_sep = lower.find(u'\\', after);
    const std::size_t name_len = (next_sep == std::u16string::npos)
        ? (lower.size() - after)
        : (next_sep - after);
    return name_len > 0;
}

bool symbian_install_root_key_is_drive_only(const std::u16string &path_or_root) {
    const std::u16string root = symbian_install_root_key(path_or_root);
    return root.size() == 3 && root[1] == u':' && root[2] == u'\\';
}

bool symbian_install_roots_overlap(const std::u16string &lhs, const std::u16string &rhs) {
    const std::u16string a = symbian_install_root_key(lhs);
    const std::u16string b = symbian_install_root_key(rhs);
    if (a.empty() || b.empty()) {
        return false;
    }
    if (symbian_install_root_key_is_drive_only(a) ||
        symbian_install_root_key_is_drive_only(b)) {
        return false;
    }
    if (a == b) {
        return true;
    }
    if (a.size() >= b.size()) {
        return a.compare(0, b.size(), b) == 0 &&
               (a.size() == b.size() || a[b.size()] == u'\\' || a[b.size()] == u'/');
    }
    return b.compare(0, a.size(), a) == 0 &&
           (b.size() == a.size() || b[a.size()] == u'\\' || b[a.size()] == u'/');
}

bool symbian_install_roots_overlap_for_eka1_binding(const std::u16string &lhs,
                                                    const std::u16string &rhs) {
    if (!symbian_install_root_key_is_specific_enough(lhs) ||
        !symbian_install_root_key_is_specific_enough(rhs)) {
        return false;
    }
    return symbian_install_roots_overlap(lhs, rhs);
}

bool symbian_paths_match_for_launch_hint(const std::u16string &app_path,
                                         const std::u16string &launch_hint) {
    if (app_path.empty() || launch_hint.empty()) {
        return false;
    }
    const std::u16string normalized_app = normalize_symbian_path_for_match(app_path);
    const std::u16string normalized_hint = normalize_symbian_path_for_match(launch_hint);
    if (normalized_app == normalized_hint) {
        return true;
    }
    if (symbian_install_roots_overlap(normalized_app, normalized_hint)) {
        return true;
    }

    // Symbian^3 / Belle store AppList paths as E:\name.exe while package
    // registries retain E:\system\programs\name.exe (see read_mandatory_info).
    if (is_eka2_short_native_executable_path(normalized_app) &&
        symbian_path_filenames_equal_ci(normalized_app, normalized_hint) &&
        symbian_path_drives_equal_ci(normalized_app, normalized_hint)) {
        return true;
    }
    if (is_eka2_short_native_executable_path(normalized_hint) &&
        symbian_path_filenames_equal_ci(normalized_app, normalized_hint) &&
        symbian_path_drives_equal_ci(normalized_app, normalized_hint)) {
        return true;
    }

    const std::u16string expanded_app =
        expand_eka2_short_native_executable_path(normalized_app);
    if (expanded_app != normalized_app && expanded_app == normalized_hint) {
        return true;
    }

    return false;
}

bool package_overlaps_app_registry(const ::eka2l1::package::object &pkg,
                                   ::eka2l1::apa_app_registry &reg,
                                   bool eka1_binding) {
    const std::u16string app_path = reg.mandatory_info.app_path.to_std_string(nullptr);
    if (app_path.empty()) {
        return false;
    }

    const std::u16string launch_hint = extract_launch_hint_from_package(pkg);
    if (!launch_hint.empty()) {
        if (symbian_paths_match_for_launch_hint(app_path, launch_hint)) {
            return true;
        }
    }

    for (const auto &desc : pkg.file_descriptions) {
        if (desc.target.empty()) {
            continue;
        }
        if (!ends_with_ucs2_ci(desc.target, u".app") &&
            !ends_with_ucs2_ci(desc.target, u".aif") &&
            !ends_with_ucs2_ci(desc.target, u".exe")) {
            continue;
        }
        const bool overlaps = eka1_binding
            ? symbian_install_roots_overlap_for_eka1_binding(desc.target, app_path)
            : symbian_install_roots_overlap(desc.target, app_path);
        if (overlaps) {
            return true;
        }
    }

    return false;
}

bool app_registry_has_launch_path(::eka2l1::apa_app_registry &reg) {
    if (reg.caps.is_hidden || is_reg_entry_probably_system_app(reg)) {
        return false;
    }
    const std::string app_path =
        ::eka2l1::common::ucs2_to_utf8(reg.mandatory_info.app_path.to_std_string(nullptr));
    return !is_text_empty(app_path);
}

std::uint32_t find_app_uid_by_launch_hint(::eka2l1::libretro::core_state &st,
                                           const std::u16string &launch_hint) {
    if (launch_hint.empty()) {
        return 0;
    }

    auto *alserv = resolve_applist(st);
    if (!alserv) {
        return 0;
    }

    const bool short_paths = active_device_uses_short_native_app_paths(st);

    for (auto &reg : alserv->get_registerations()) {
        if (!app_registry_has_launch_path(reg)) {
            continue;
        }
        std::u16string app_path = reg.mandatory_info.app_path.to_std_string(nullptr);
        if (short_paths) {
            app_path = resolve_app_path_for_display(st, app_path);
        }
        if (symbian_paths_match_for_launch_hint(app_path, launch_hint)) {
            return reg.mandatory_info.uid;
        }
        // Package registries often list c:\private\{uid}\game.exe while AppList on
        // Symbian^3 / Belle stores the shortened e:\game.exe launch path.
        if (short_paths &&
            symbian_path_filenames_equal_ci(app_path, launch_hint)) {
            return reg.mandatory_info.uid;
        }
    }
    return 0;
}

bool is_active_device_eka1(::eka2l1::libretro::core_state &st) {
    auto *symsys = st.symsys.get();
    if (!symsys) {
        return false;
    }

    auto *dvc = symsys->get_device_manager();
    if (!dvc || dvc->total() == 0) {
        return false;
    }

    const std::int32_t active = dvc->get_current_index();
    if (active < 0 || static_cast<std::size_t>(active) >= dvc->total()) {
        return false;
    }

    return is_epocver_eka1(dvc->get_devices()[static_cast<std::size_t>(active)].ver);
}

std::uint32_t find_visible_app_uid_by_package_launch_basenames(
        ::eka2l1::libretro::core_state &st,
        const ::eka2l1::package::object &pkg);
std::uint32_t find_visible_programs_launcher_for_hidden_package(
        ::eka2l1::libretro::core_state &st,
        const ::eka2l1::package::object &pkg);

bool is_multi_exe_split_launch_package(::eka2l1::libretro::core_state &st,
                                       const ::eka2l1::package::object &pkg) {
    auto *alserv = resolve_applist(st);
    if (!alserv) {
        return false;
    }

    const std::string pkg_name = ::eka2l1::common::lowercase_string(
        ::eka2l1::common::ucs2_to_utf8(pkg.package_name));
    if (pkg_name.find("n-gage") != std::string::npos) {
        return true;
    }

    auto *pkg_reg = alserv->get_registration(pkg.uid);
    if (!pkg_reg || !pkg_reg->caps.is_hidden) {
        return false;
    }

    const std::string stub_base = ::eka2l1::common::lowercase_string(
        ::eka2l1::common::ucs2_to_utf8(
            ::eka2l1::filename(pkg_reg->mandatory_info.app_path.to_std_string(nullptr), true)));
    if (stub_base.empty()) {
        return false;
    }

    char uid_token_lower[16];
    char uid_token_upper[16];
    std::snprintf(uid_token_lower, sizeof(uid_token_lower), "%08x", pkg.uid);
    std::snprintf(uid_token_upper, sizeof(uid_token_upper), "%08X", pkg.uid);

    // N-Gage 2.0 pattern: hidden ngiplay{UID}.exe stub at the package UID.
    if (stub_base.find("ngiplay") != std::string::npos &&
        (stub_base.find(uid_token_lower) != std::string::npos ||
         stub_base.find(uid_token_upper) != std::string::npos)) {
        return true;
    }

    return false;
}

std::uint32_t resolve_split_launch_app_uid_for_package(
        ::eka2l1::libretro::core_state &st,
        const ::eka2l1::package::object &pkg) {
    auto *alserv = resolve_applist(st);
    if (!alserv) {
        return 0;
    }

    const std::u16string launch_hint = extract_launch_hint_from_package(pkg);
    if (!launch_hint.empty()) {
        if (const std::uint32_t uid = find_app_uid_by_launch_hint(st, launch_hint)) {
            return uid;
        }
    }

    for (const auto &desc : pkg.file_descriptions) {
        if (desc.target.empty()) {
            continue;
        }
        if (!ends_with_ucs2_ci(desc.target, u".app") &&
            !ends_with_ucs2_ci(desc.target, u".aif") &&
            !ends_with_ucs2_ci(desc.target, u".exe")) {
            continue;
        }
        std::u16string hint = desc.target;
        if (!hint.empty() && hint[0] == u'!') {
            hint[0] = u'e';
        }
        const std::uint32_t uid = find_app_uid_by_launch_hint(st, hint);
        if (uid == 0) {
            continue;
        }
        auto *reg = alserv->get_registration(uid);
        if (!reg) {
            continue;
        }
        if (!reg->caps.is_hidden && !is_reg_entry_probably_system_app(*reg)) {
            return uid;
        }
    }

    if (const std::uint32_t uid = find_visible_app_uid_by_package_launch_basenames(st, pkg)) {
        return uid;
    }

    return find_visible_programs_launcher_for_hidden_package(st, pkg);
}

bool package_confirms_app_uid_binding(::eka2l1::libretro::core_state &st,
                                      const ::eka2l1::package::object &pkg,
                                      std::uint32_t app_uid) {
    auto *alserv = resolve_applist(st);
    if (!alserv) {
        return false;
    }

    auto *reg = alserv->get_registration(app_uid);
    if (!reg || !app_registry_has_launch_path(*reg)) {
        return false;
    }

    // EKA2 new SIS default: package UID == launch UID.
    if (!is_active_device_eka1(st) && pkg.uid == app_uid) {
        return app_registry_has_launch_path(*reg);
    }

    if (!is_active_device_eka1(st) && !is_multi_exe_split_launch_package(st, pkg)) {
        return false;
    }

    if (resolve_split_launch_app_uid_for_package(st, pkg) == app_uid) {
        return true;
    }

    const std::u16string launch_hint = extract_launch_hint_from_package(pkg);
    if (launch_hint.empty()) {
        return false;
    }

    const std::u16string app_path = resolve_app_path_for_display(st,
        reg->mandatory_info.app_path.to_std_string(nullptr));
    if (symbian_paths_match_for_launch_hint(app_path, launch_hint)) {
        return true;
    }

    if (active_device_uses_short_native_app_paths(st) &&
        symbian_path_filenames_equal_ci(app_path, launch_hint)) {
        return true;
    }

    return false;
}

std::vector<package_key> collect_old_sis_bind_package_candidates(
        ::eka2l1::manager::packages *pkgs, const std::set<package_key> &new_packages,
        std::uint32_t parse_package_uid, const std::u16string &launch_hint) {
    std::vector<package_key> candidates;
    if (!new_packages.empty()) {
        candidates.assign(new_packages.begin(), new_packages.end());
        return candidates;
    }
    if (!pkgs) {
        if (parse_package_uid != 0) {
            candidates.push_back({parse_package_uid, 0});
        }
        return candidates;
    }

    for (const auto &[uid_key, pkg] : *pkgs) {
        if (!pkg.is_removable) {
            continue;
        }
        const package_key key{pkg.uid, pkg.index};
        if (parse_package_uid != 0 && pkg.uid == parse_package_uid) {
            candidates.push_back(key);
            continue;
        }
        if (launch_hint.empty()) {
            continue;
        }
        for (const auto &desc : pkg.file_descriptions) {
            if (symbian_paths_match_for_launch_hint(desc.target, launch_hint)) {
                candidates.push_back(key);
                break;
            }
        }
    }

    if (candidates.empty() && parse_package_uid != 0) {
        candidates.push_back({parse_package_uid, 0});
    }
    return candidates;
}

std::uint32_t find_visible_app_uid_by_package_launch_basenames(
        ::eka2l1::libretro::core_state &st,
        const ::eka2l1::package::object &pkg) {
    auto *alserv = resolve_applist(st);
    if (!alserv) {
        return 0;
    }

    std::set<std::u16string> basenames;
    for (const auto &desc : pkg.file_descriptions) {
        if (desc.target.empty()) {
            continue;
        }
        if (!ends_with_ucs2_ci(desc.target, u".app") &&
            !ends_with_ucs2_ci(desc.target, u".aif") &&
            !ends_with_ucs2_ci(desc.target, u".exe")) {
            continue;
        }
        const std::u16string base =
            ::eka2l1::common::lowercase_ucs2_string(::eka2l1::filename(desc.target, true));
        if (!base.empty()) {
            basenames.insert(base);
        }
    }
    if (basenames.empty()) {
        return 0;
    }

    const bool short_paths = active_device_uses_short_native_app_paths(st);
    for (auto &reg : alserv->get_registerations()) {
        if (!app_registry_has_launch_path(reg)) {
            continue;
        }
        std::u16string app_path = reg.mandatory_info.app_path.to_std_string(nullptr);
        if (short_paths) {
            app_path = resolve_app_path_for_display(st, app_path);
        }
        const std::u16string base =
            ::eka2l1::common::lowercase_ucs2_string(::eka2l1::filename(app_path, true));
        if (base.empty() || basenames.find(base) == basenames.end()) {
            continue;
        }
        if (!reg.caps.is_hidden && !is_reg_entry_probably_system_app(reg)) {
            return reg.mandatory_info.uid;
        }
    }

    return 0;
}

std::uint32_t find_visible_programs_launcher_for_hidden_package(
        ::eka2l1::libretro::core_state &st,
        const ::eka2l1::package::object &pkg) {
    auto *alserv = resolve_applist(st);
    if (!alserv) {
        return 0;
    }

    auto *pkg_reg = alserv->get_registration(pkg.uid);
    if (!pkg_reg || !pkg_reg->caps.is_hidden) {
        return 0;
    }

    bool package_touches_programs = false;
    for (const auto &desc : pkg.file_descriptions) {
        if (desc.target.empty()) {
            continue;
        }
        const std::u16string lower =
            ::eka2l1::common::lowercase_ucs2_string(desc.target);
        if (lower.find(u"\\system\\programs\\") == std::u16string::npos) {
            continue;
        }
        if (ends_with_ucs2_ci(desc.target, u".exe") ||
            ends_with_ucs2_ci(desc.target, u".app")) {
            package_touches_programs = true;
            break;
        }
    }
    if (!package_touches_programs) {
        return 0;
    }

    char uid_token_lower[16];
    char uid_token_upper[16];
    std::snprintf(uid_token_lower, sizeof(uid_token_lower), "%08x", pkg.uid);
    std::snprintf(uid_token_upper, sizeof(uid_token_upper), "%08X", pkg.uid);

    const std::string pkg_name = ::eka2l1::common::lowercase_string(
        ::eka2l1::common::ucs2_to_utf8(pkg.package_name));
    const bool probably_ngage = pkg_name.find("n-gage") != std::string::npos;

    if (probably_ngage) {
        for (auto &reg : alserv->get_registerations()) {
            if (!app_registry_has_launch_path(reg)) {
                continue;
            }
            std::u16string app_path = resolve_app_path_for_display(st,
                reg.mandatory_info.app_path.to_std_string(nullptr));
            const std::string base = ::eka2l1::common::lowercase_string(
                ::eka2l1::common::ucs2_to_utf8(::eka2l1::filename(app_path, true)));
            if (base == "playserver.exe") {
                return reg.mandatory_info.uid;
            }
        }
    }

    for (auto &reg : alserv->get_registerations()) {
        if (!app_registry_has_launch_path(reg)) {
            continue;
        }
        std::u16string app_path = resolve_app_path_for_display(st,
            reg.mandatory_info.app_path.to_std_string(nullptr));
        const std::u16string lower =
            ::eka2l1::common::lowercase_ucs2_string(app_path);
        if (lower.find(u"\\system\\programs\\") == std::u16string::npos) {
            continue;
        }

        const std::string base =
            ::eka2l1::common::lowercase_string(
                ::eka2l1::common::ucs2_to_utf8(::eka2l1::filename(app_path, true)));
        if (base.find(uid_token_lower) != std::string::npos ||
            base.find(::eka2l1::common::lowercase_string(uid_token_upper)) != std::string::npos) {
            continue;
        }

        return reg.mandatory_info.uid;
    }

    return 0;
}

std::uint32_t find_app_uid_for_package(::eka2l1::libretro::core_state &st,
                                       const ::eka2l1::package::object &pkg) {
    auto *alserv = resolve_applist(st);
    if (!alserv) {
        return 0;
    }

    const bool eka1 = is_active_device_eka1(st);

    if (eka1) {
        const std::u16string launch_hint = extract_launch_hint_from_package(pkg);
        if (!launch_hint.empty()) {
            if (const std::uint32_t uid = find_app_uid_by_launch_hint(st, launch_hint)) {
                return uid;
            }
        }
    } else {
        if (auto *reg = alserv->get_registration(pkg.uid)) {
            if (app_registry_has_launch_path(*reg)) {
                return reg->mandatory_info.uid;
            }
        }

        if (!is_multi_exe_split_launch_package(st, pkg)) {
            return 0;
        }

        return resolve_split_launch_app_uid_for_package(st, pkg);
    }

    for (auto &reg : alserv->get_registerations()) {
        if (!app_registry_has_launch_path(reg)) {
            continue;
        }
        if (package_overlaps_app_registry(pkg, reg, eka1)) {
            return reg.mandatory_info.uid;
        }
    }

    return 0;
}

void write_compatible_device_entry(std::size_t index, const ::eka2l1::device &dvc,
                                   const std::string &storage,
                                   std::string &firmware_code, std::string &manufacturer,
                                   std::string &model, std::string &symbian_platform,
                                   retro_eka2l1_device_entry &out) {
    const screen_size_px scr = read_device_default_screen(storage, dvc);
    firmware_code = dvc.firmware_code;
    manufacturer  = dvc.manufacturer;
    model         = dvc.model;

    out = {};
    out.index         = static_cast<uint32_t>(index);
    out.epoc_version  = static_cast<uint32_t>(dvc.ver);
    out.machine_uid   = dvc.machine_uid;
    out.firmware_code = firmware_code.c_str();
    out.manufacturer  = manufacturer.c_str();
    out.model         = model.c_str();
    apply_symbian_version_to_entry(out, dvc.ver, symbian_platform);
    out.screen_width  = scr.width;
    out.screen_height = scr.height;
}

void fill_compatible_device_into_install_cache(::eka2l1::libretro::core_state &st,
                                               std::size_t device_index,
                                               install_game_result_cache &cache) {
    auto *symsys = st.symsys.get();
    if (!symsys) {
        cache.result.app.compatible_device = {};
        return;
    }

    auto *dvc = symsys->get_device_manager();
    if (!dvc || device_index >= dvc->total()) {
        cache.result.app.compatible_device = {};
        return;
    }

    const std::string &storage =
        (st.config && !st.config->storage.empty())
            ? st.config->storage
            : ::eka2l1::libretro::resolve_storage_dir(st.system_dir, st.save_dir);

    write_compatible_device_entry(device_index, dvc->get_devices()[device_index], storage,
        cache.compatible_firmware_code, cache.compatible_manufacturer, cache.compatible_model,
        cache.compatible_symbian_platform, cache.result.app.compatible_device);
}

void fill_compatible_device_into_game_slot(::eka2l1::libretro::core_state &st,
                                           std::size_t device_index,
                                           game_slot_cache &slot) {
    auto *symsys = st.symsys.get();
    if (!symsys) {
        slot.entry.app.compatible_device = {};
        return;
    }

    auto *dvc = symsys->get_device_manager();
    if (!dvc || device_index >= dvc->total()) {
        slot.entry.app.compatible_device = {};
        return;
    }

    const std::string &storage =
        (st.config && !st.config->storage.empty())
            ? st.config->storage
            : ::eka2l1::libretro::resolve_storage_dir(st.system_dir, st.save_dir);

    write_compatible_device_entry(device_index, dvc->get_devices()[device_index], storage,
        slot.compatible_firmware_code, slot.compatible_manufacturer, slot.compatible_model,
        slot.compatible_symbian_platform, slot.entry.app.compatible_device);
}

void uninstall_new_packages(::eka2l1::system *sys, ::eka2l1::manager::packages *pkgs,
                            const std::set<package_key> &packages_before) {
    if (!sys || !pkgs) {
        return;
    }

    std::vector<package_key> to_remove;
    for (const auto &[uid_key, pkg] : *pkgs) {
        if (!pkg.is_removable) {
            continue;
        }
        const package_key key{pkg.uid, pkg.index};
        if (packages_before.find(key) != packages_before.end()) {
            continue;
        }
        to_remove.push_back(key);
    }

    for (const auto &key : to_remove) {
        if (auto *obj = pkgs->package(static_cast<::eka2l1::manager::uid>(key.first), key.second)) {
            pkgs->uninstall_package(*obj);
        }
    }
}

struct bound_user_game_group {
    std::uint32_t app_uid = 0;
    std::vector<package_key> package_keys;
};

std::vector<bound_user_game_group> collect_bound_user_game_groups(
        ::eka2l1::libretro::core_state &st, ::eka2l1::manager::packages *pkgs) {
    std::map<std::uint32_t, bound_user_game_group> grouped;
    if (!pkgs) {
        return {};
    }

    const bool eka1 = is_active_device_eka1(st);

    for (const auto &[uid_key, pkg] : *pkgs) {
        if (!pkg.is_removable) {
            continue;
        }

        const std::uint32_t app_uid = find_app_uid_for_package(st, pkg);
        if (app_uid == 0) {
            continue;
        }

        // Launch-hint cross-check is required on EKA1 where package UID != app UID.
        // On EKA2 (incl. Belle) pkg.uid == app_uid is authoritative except for
        // multi-exe split-launch packages (N-Gage 2.0).
        if (eka1 && !package_confirms_app_uid_binding(st, pkg, app_uid)) {
            continue;
        }
        if (!eka1 && pkg.uid != app_uid &&
            !is_multi_exe_split_launch_package(st, pkg)) {
            continue;
        }
        if (!eka1 && pkg.uid != app_uid &&
            !package_confirms_app_uid_binding(st, pkg, app_uid)) {
            continue;
        }

        auto &group = grouped[app_uid];
        group.app_uid = app_uid;
        group.package_keys.push_back({pkg.uid, pkg.index});
    }

    std::vector<bound_user_game_group> out;
    out.reserve(grouped.size());
    for (auto &pair : grouped) {
        out.push_back(std::move(pair.second));
    }
    return out;
}

void fill_install_packages_for_uid(::eka2l1::manager::packages *pkgs, std::uint32_t package_uid,
                                   install_game_result_cache &cache) {
    std::vector<package_key> keys;
    if (pkgs) {
        for (const auto &[uid_key, pkg] : *pkgs) {
            if (!pkg.is_removable || pkg.uid != package_uid) {
                continue;
            }
            keys.push_back({pkg.uid, pkg.index});
        }
    }
    fill_install_packages_for_keys(pkgs, keys, cache);
}

bool bind_new_sis_install_result(::eka2l1::libretro::core_state &st, std::uint32_t app_uid,
                                 std::uint32_t package_uid, install_game_result_cache &cache,
                                 std::size_t &out_device_index, std::uint32_t &out_app_uid) {
    auto *symsys = st.symsys.get();
    if (!symsys || !st.config || app_uid == 0 || package_uid == 0) {
        return false;
    }

    auto *dvc = symsys->get_device_manager();
    auto *pkgs = symsys->get_packages();
    if (!dvc || !pkgs) {
        return false;
    }

    const auto &devices = dvc->get_devices();
    const std::uint8_t saved_device = static_cast<std::uint8_t>(st.config->device);
    const std::size_t device_count = devices.size();

    for (std::size_t i = 0; i < device_count; ++i) {
        if (!device_eligible_for_new_sis_binding(devices[i])) {
            continue;
        }
        if (!activate_firmware_profile(st, i)) {
            continue;
        }

        auto *pkg = pkgs->package(static_cast<::eka2l1::manager::uid>(package_uid), 0);
        if (!pkg) {
            continue;
        }

        std::uint32_t resolved_app_uid = find_app_uid_for_package(st, *pkg);
        if (resolved_app_uid == 0) {
            continue;
        }
        if (!fill_app_entry_for_uid(st, resolved_app_uid, cache, false)) {
            continue;
        }
        if (is_text_empty(cache.app_path)) {
            continue;
        }
        (void)fill_app_entry_for_uid(st, resolved_app_uid, cache, true);

        fill_install_packages_for_uid(pkgs, package_uid, cache);
        if (cache.result.package_count == 0) {
            continue;
        }

        cache.result.app.is_user_installed = true;
        fill_compatible_device_into_install_cache(st, i, cache);
        out_device_index = i;
        out_app_uid = resolved_app_uid;
        restore_saved_device_index(symsys, saved_device, device_count);
        return true;
    }

    restore_saved_device_index(symsys, saved_device, device_count);
    return false;
}

bool bind_old_sis_install_result(::eka2l1::libretro::core_state &st,
                                 const std::u16string &launch_hint,
                                 const std::vector<package_key> &package_candidates,
                                 install_game_result_cache &cache,
                                 std::size_t &out_device_index, std::uint32_t &out_app_uid) {
    auto *symsys = st.symsys.get();
    if (!symsys || !st.config || package_candidates.empty()) {
        return false;
    }

    auto *dvc = symsys->get_device_manager();
    auto *pkgs = symsys->get_packages();
    if (!dvc || !pkgs) {
        return false;
    }

    const auto &devices = dvc->get_devices();
    const std::uint8_t saved_device = static_cast<std::uint8_t>(st.config->device);
    const std::size_t device_count = devices.size();

    for (std::size_t i = 0; i < device_count; ++i) {
        if (!device_eligible_for_old_sis_binding(devices[i])) {
            continue;
        }
        if (!activate_firmware_profile(st, i)) {
            continue;
        }

        for (const package_key &candidate : package_candidates) {
            auto *pkg = pkgs->package(static_cast<::eka2l1::manager::uid>(candidate.first),
                candidate.second);
            if (!pkg) {
                continue;
            }

            std::uint32_t app_uid = 0;
            if (!launch_hint.empty()) {
                app_uid = find_app_uid_by_launch_hint(st, launch_hint);
            }
            if (app_uid == 0) {
                app_uid = find_app_uid_for_package(st, *pkg);
            }
            if (app_uid == 0) {
                continue;
            }
            if (!fill_app_entry_for_uid(st, app_uid, cache, false)) {
                continue;
            }
            if (is_text_empty(cache.app_path)) {
                continue;
            }
            (void)fill_app_entry_for_uid(st, app_uid, cache, true);

            fill_install_packages_for_uid(pkgs, pkg->uid, cache);
            if (cache.result.package_count == 0) {
                continue;
            }

            cache.result.app.is_user_installed = true;
            fill_compatible_device_into_install_cache(st, i, cache);
            out_device_index = i;
            out_app_uid = app_uid;
            restore_saved_device_index(symsys, saved_device, device_count);
            return true;
        }
    }

    restore_saved_device_index(symsys, saved_device, device_count);
    return false;
}

void fill_packages_for_keys(::eka2l1::manager::packages *pkgs,
                            const std::vector<package_key> &keys,
                            game_slot_cache &slot) {
    slot.packages.clear();
    slot.package_names.clear();
    slot.vendor_names.clear();
    if (!pkgs) {
        slot.entry.packages      = nullptr;
        slot.entry.package_count = 0;
        return;
    }

    slot.package_names.reserve(keys.size());
    slot.vendor_names.reserve(keys.size());
    slot.packages.reserve(keys.size());
    for (const package_key &key : keys) {
        auto *obj = pkgs->package(static_cast<::eka2l1::manager::uid>(key.first), key.second);
        if (!obj || !obj->is_removable) {
            continue;
        }
        slot.package_names.push_back(::eka2l1::common::ucs2_to_utf8(obj->package_name));
        slot.vendor_names.push_back(::eka2l1::common::ucs2_to_utf8(obj->vendor_name));

        retro_eka2l1_install_game_package p{};
        p.uid   = obj->uid;
        p.index = obj->index;
        slot.packages.push_back(p);
    }

    rebase_package_string_pointers(slot.packages, slot.package_names, slot.vendor_names);
    slot.entry.packages      = slot.packages.empty() ? nullptr : slot.packages.data();
    slot.entry.package_count = static_cast<uint32_t>(slot.packages.size());
}

std::set<package_key> diff_new_package_keys(const std::set<package_key> &before,
                                            ::eka2l1::manager::packages *pkgs) {
    std::set<package_key> added;
    if (!pkgs) {
        return added;
    }
    for (const auto &[uid_key, pkg] : *pkgs) {
        if (!pkg.is_removable) {
            continue;
        }
        const package_key key{pkg.uid, pkg.index};
        if (before.find(key) == before.end()) {
            added.insert(key);
        }
    }
    return added;
}

const char *sis_type_label(const ::eka2l1::loader::sis_type type) {
    switch (type) {
    case ::eka2l1::loader::sis_type_old:
        return "old";
    case ::eka2l1::loader::sis_type_new:
        return "new";
    case ::eka2l1::loader::sis_type_new_stub:
        return "stub";
    default:
        return "unknown";
    }
}

struct sis_payload_stats {
    std::size_t install_files = 0;
    std::size_t data_unit_blocks = 0;
    std::size_t payload_blobs = 0;
    std::uint32_t primary_uid = 0;
};

bool parse_sis_install_metadata(const std::string &path, sis_payload_stats &out) {
    const auto sis_ver = ::eka2l1::loader::identify_sis_type(path);
    if (!sis_ver || *sis_ver == ::eka2l1::loader::sis_type_old) {
        return false;
    }

    const bool is_stub = *sis_ver == ::eka2l1::loader::sis_type_new_stub;
    const ::eka2l1::loader::sis_contents contents = ::eka2l1::loader::parse_sis(path, is_stub);

    out.primary_uid = contents.controller.info.uid.uid;
    out.install_files = contents.controller.install_block.files.fields.size();
    out.data_unit_blocks = contents.data.data_units.fields.size();
    out.payload_blobs = 0;
    for (const auto &block : contents.data.data_units.fields) {
        const auto *data_unit =
            reinterpret_cast<const ::eka2l1::loader::sis_data_unit *>(block.get());
        if (data_unit) {
            out.payload_blobs += data_unit->data_unit.fields.size();
        }
    }
    return true;
}

std::uint32_t read_sis_primary_uid(const std::string &path) {
    sis_payload_stats stats{};
    if (!parse_sis_install_metadata(path, stats)) {
        return 0;
    }
    return stats.primary_uid;
}

bool package_has_materialized_files(::eka2l1::system *sys, std::uint32_t uid) {
    if (!sys) {
        return false;
    }

    auto *pkgs = sys->get_packages();
    auto *io = sys->get_io_system();
    if (pkgs) {
        if (auto *obj = pkgs->package(static_cast<::eka2l1::manager::uid>(uid), 0)) {
            for (const auto &desc : obj->file_descriptions) {
                if (io && io->exist(desc.target)) {
                    return true;
                }
            }
        }
    }

    auto *cfg = sys->get_config();
    if (!cfg || cfg->storage.empty()) {
        return false;
    }

    char uid_upper[16];
    char uid_lower[16];
    std::snprintf(uid_upper, sizeof(uid_upper), "%08X", uid);
    std::snprintf(uid_lower, sizeof(uid_lower), "%08x", uid);

    for (const char *drive_sub : {"drives/c/private", "drives/d/private", "drives/e/private"}) {
        const std::string priv_upper = ::eka2l1::add_path(cfg->storage,
            ::eka2l1::add_path(drive_sub, uid_upper));
        const std::string priv_lower = ::eka2l1::add_path(cfg->storage,
            ::eka2l1::add_path(drive_sub, uid_lower));
        if (::eka2l1::common::exists(priv_upper) || ::eka2l1::common::exists(priv_lower)) {
            return true;
        }
    }

    return false;
}

bool any_package_keys_have_materialized_files(::eka2l1::system *sys,
                                              const std::set<package_key> &keys) {
    for (const package_key &key : keys) {
        if (package_has_materialized_files(sys, key.first)) {
            return true;
        }
    }
    return false;
}

bool uninstall_package_uid(::eka2l1::manager::packages *pkgs, std::uint32_t uid) {
    if (!pkgs) {
        return false;
    }
    auto *obj = pkgs->package(static_cast<::eka2l1::manager::uid>(uid), 0);
    if (!obj) {
        return false;
    }
    return pkgs->uninstall_package(*obj);
}

void purge_stale_removable_packages(core_state &st) {
    auto *sys = st.symsys.get();
    auto *pkgs = sys ? sys->get_packages() : nullptr;
    if (!pkgs) {
        return;
    }

    std::vector<std::pair<std::uint32_t, std::int32_t>> stale;
    for (const auto &[uid_key, pkg] : *pkgs) {
        if (!pkg.is_removable) {
            continue;
        }
        if (!package_has_materialized_files(sys, pkg.uid)) {
            stale.emplace_back(pkg.uid, pkg.index);
        }
    }

    for (const auto &[uid, index] : stale) {
        if (auto *obj = pkgs->package(static_cast<::eka2l1::manager::uid>(uid), index)) {
            EKA2L1_LR_LOG(RETRO_LOG_INFO,
                "[eka2l1-lr] purging stale package 0x%08X index=%d "
                "(registry present but no materialized files on C/D/E)\n",
                uid, index);
            pkgs->remove_registeration(*obj);
        }
    }
}

void purge_orphan_package_if_needed(::eka2l1::system *sys, std::uint32_t uid) {
    if (!sys || uid == 0) {
        return;
    }

    auto *pkgs = sys->get_packages();
    if (!pkgs || !pkgs->package(static_cast<::eka2l1::manager::uid>(uid), 0)) {
        return;
    }
    if (package_has_materialized_files(sys, uid)) {
        return;
    }

    EKA2L1_LR_LOG(RETRO_LOG_WARN,
        "[eka2l1-lr] install_game: removing orphan package registry 0x%08X "
        "(registry present but no materialized files on C/D/E)\n",
        uid);
    uninstall_package_uid(pkgs, uid);
}

enum retro_eka2l1_install_error map_package_install_result(
        ::eka2l1::package::installation_result rc) {
    switch (rc) {
        case ::eka2l1::package::installation_result_success:
            return RETRO_EKA2L1_INSTALL_OK;
        case ::eka2l1::package::installation_result_aborted:
            return RETRO_EKA2L1_INSTALL_ABORTED;
        case ::eka2l1::package::installation_result_invalid:
            return RETRO_EKA2L1_INSTALL_INVALID_PACKAGE;
        default:
            return RETRO_EKA2L1_INSTALL_UNKNOWN;
    }
}

bool fill_install_game_app_metadata(core_state &st, ::eka2l1::manager::packages *pkgs,
                                    std::uint32_t uid, install_game_result_cache &cache) {
    auto *dvc = st.symsys ? st.symsys->get_device_manager() : nullptr;
    const std::size_t query_device_index = dvc && dvc->get_current_index() >= 0
        ? static_cast<std::size_t>(dvc->get_current_index())
        : 0;

    const sis_install_generation generation = is_active_device_eka1(st)
        ? sis_install_generation::eka1_old_sis
        : sis_install_generation::eka2_new_sis;

    const bool have_reg = fill_app_entry_for_uid(st, uid, cache);
    if (have_reg) {
        if (is_text_empty(cache.short_caption) || is_text_empty(cache.long_caption)) {
            resolve_app_captions_via_sis_firmware_traversal(st, uid, generation,
                query_device_index, cache);
        }
        if (is_text_empty(cache.short_caption) && is_text_empty(cache.long_caption) &&
            fill_app_stub_from_package(pkgs, uid, cache)) {
            return true;
        }
        return !is_text_empty(cache.app_path) ||
               !is_text_empty(cache.short_caption) ||
               !is_text_empty(cache.long_caption);
    }
    if (fill_app_entry_for_uid_across_devices(st, uid, cache, generation)) {
        return true;
    }
    if (fill_app_stub_from_package(pkgs, uid, cache)) {
        return true;
    }
    cache.result.app = {};
    cache.result.app.uid = uid;
    cache.result.app.is_user_installed = true;
    return false;
}

void apply_install_cache_to_game_slot(const install_game_result_cache &cache,
                                      game_slot_cache &slot) {
    slot.short_caption = cache.short_caption;
    slot.long_caption  = cache.long_caption;
    slot.app_path      = cache.app_path;
    slot.icon_png      = cache.icon_png;
    slot.compatible_firmware_code = cache.compatible_firmware_code;
    slot.compatible_manufacturer = cache.compatible_manufacturer;
    slot.compatible_model = cache.compatible_model;
    slot.compatible_symbian_platform = cache.compatible_symbian_platform;

    slot.entry.app = cache.result.app;
    slot.entry.app.short_caption = slot.short_caption.c_str();
    slot.entry.app.long_caption  = slot.long_caption.c_str();
    slot.entry.app.app_path      = slot.app_path.c_str();
    slot.entry.app.compatible_device = cache.result.app.compatible_device;
    if (!slot.icon_png.empty()) {
        slot.entry.app.icon_file      = slot.icon_png.data();
        slot.entry.app.icon_file_size = slot.icon_png.size();
    } else {
        slot.entry.app.icon_file      = nullptr;
        slot.entry.app.icon_file_size = 0;
    }
}

void finalize_game_slot_pointers(game_slot_cache &slot) {
    slot.entry.app.short_caption = slot.short_caption.empty()
        ? nullptr
        : slot.short_caption.c_str();
    slot.entry.app.long_caption = slot.long_caption.empty()
        ? nullptr
        : slot.long_caption.c_str();
    slot.entry.app.app_path = slot.app_path.empty()
        ? nullptr
        : slot.app_path.c_str();
    if (!slot.icon_png.empty()) {
        slot.entry.app.icon_file      = slot.icon_png.data();
        slot.entry.app.icon_file_size = slot.icon_png.size();
    } else {
        slot.entry.app.icon_file      = nullptr;
        slot.entry.app.icon_file_size = 0;
    }
    rebase_package_string_pointers(slot.packages, slot.package_names, slot.vendor_names);
    rebase_device_entry_string_pointers(slot.entry.app.compatible_device,
        slot.compatible_firmware_code, slot.compatible_manufacturer,
        slot.compatible_model, slot.compatible_symbian_platform);
    slot.entry.packages      = slot.packages.empty() ? nullptr : slot.packages.data();
    slot.entry.package_count = static_cast<uint32_t>(slot.packages.size());
}

bool fill_game_slot_app_metadata(::eka2l1::libretro::core_state &st,
                                 ::eka2l1::manager::packages *pkgs,
                                 std::uint32_t uid,
                                 game_slot_cache &slot,
                                 bool refresh_applist) {
    install_game_result_cache cache;
    if (refresh_applist) {
        refresh_applist_registries(st);
    }
    if (!fill_install_game_app_metadata(st, pkgs, uid, cache)) {
        slot.entry.app = {};
        slot.entry.app.uid = uid;
        slot.entry.app.is_user_installed = false;
        return false;
    }
    apply_install_cache_to_game_slot(cache, slot);
    if (pkgs && pkgs->package(static_cast<::eka2l1::manager::uid>(uid), 0)) {
        for (const auto &[uid_key, pkg] : *pkgs) {
            if (pkg.is_removable && pkg.uid == uid) {
                slot.entry.app.is_user_installed = true;
                break;
            }
        }
    }
    return true;
}

bool uid_has_removable_package(::eka2l1::manager::packages *pkgs, std::uint32_t uid) {
    if (!pkgs) {
        return false;
    }
    for (const auto &[uid_key, pkg] : *pkgs) {
        if (pkg.is_removable && pkg.uid == uid) {
            return true;
        }
    }
    return false;
}

std::set<std::uint32_t> collect_game_uids(::eka2l1::libretro::core_state &st,
                                          ::eka2l1::manager::packages *pkgs,
                                          std::uint32_t app_kinds) {
    std::uint32_t kinds = app_kinds;
    if (kinds == 0) {
        kinds = RETRO_EKA2L1_APP_KIND_USER;
    } else if (kinds == RETRO_EKA2L1_APP_KIND_ALL) {
        kinds = RETRO_EKA2L1_APP_KIND_SYSTEM |
                RETRO_EKA2L1_APP_KIND_FIRMWARE |
                RETRO_EKA2L1_APP_KIND_USER;
    }

    const bool want_system   = (kinds & RETRO_EKA2L1_APP_KIND_SYSTEM) != 0;
    const bool want_firmware = (kinds & RETRO_EKA2L1_APP_KIND_FIRMWARE) != 0;

    std::set<std::uint32_t> uids;

    if (want_system || want_firmware) {
        auto *alserv = resolve_applist(st);
        if (alserv) {
            for (auto &reg : alserv->get_registerations()) {
                if (reg.caps.is_hidden) {
                    continue;
                }

                const std::uint32_t uid = reg.mandatory_info.uid;
                const bool is_system = is_reg_entry_probably_system_app(reg);

                if (is_system) {
                    if (want_system) {
                        uids.insert(uid);
                    }
                } else if (want_firmware && !uid_has_removable_package(pkgs, uid)) {
                    uids.insert(uid);
                }
            }
        }
    }

    return uids;
}

void fill_packages_for_uid(::eka2l1::manager::packages *pkgs, std::uint32_t uid,
                           game_slot_cache &slot) {
    slot.packages.clear();
    slot.package_names.clear();
    slot.vendor_names.clear();
    if (!pkgs) {
        slot.entry.packages      = nullptr;
        slot.entry.package_count = 0;
        return;
    }

    for (const auto &[uid_key, pkg] : *pkgs) {
        if (!pkg.is_removable || pkg.uid != uid) {
            continue;
        }
        slot.package_names.push_back(::eka2l1::common::ucs2_to_utf8(pkg.package_name));
        slot.vendor_names.push_back(::eka2l1::common::ucs2_to_utf8(pkg.vendor_name));

        retro_eka2l1_install_game_package p{};
        p.uid   = pkg.uid;
        p.index = pkg.index;
        slot.packages.push_back(p);
    }

    rebase_package_string_pointers(slot.packages, slot.package_names, slot.vendor_names);
    slot.entry.packages      = slot.packages.empty() ? nullptr : slot.packages.data();
    slot.entry.package_count = static_cast<uint32_t>(slot.packages.size());
}

bool append_ngage_card_user_game(::eka2l1::libretro::core_state &st,
                                 std::size_t device_index,
                                 std::set<std::uint32_t> &added_app_uids,
                                 game_list_cache &games_cache) {
    auto *symsys = st.symsys.get();
    if (!symsys) {
        return false;
    }

    ::eka2l1::apa_app_registry ngage_reg;
    if (!symsys->get_ngage_game_info_mounted(ngage_reg)) {
        return false;
    }

    const std::uint32_t uid = ngage_reg.mandatory_info.uid;
    if (uid == 0 || added_app_uids.find(uid) != added_app_uids.end()) {
        return false;
    }

    install_game_result_cache cache{};
    if (!fill_app_entry_for_uid(st, uid, cache) ||
        (is_text_empty(cache.short_caption) && is_text_empty(cache.long_caption))) {
        enrich_ngage_registry_from_mounted_e(st, ngage_reg);
        if (!fill_app_entry_from_registry(st, ngage_reg, cache)) {
            return false;
        }
    }
    if (is_text_empty(cache.app_path)) {
        return false;
    }

    finalize_ngage_install_cache_paths(cache);

    game_slot_cache slot{};
    apply_install_cache_to_game_slot(cache, slot);
    slot.entry.app.is_user_installed = true;
    fill_compatible_device_into_game_slot(st, device_index, slot);
    added_app_uids.insert(uid);
    games_cache.slots.push_back(std::move(slot));
    finalize_game_slot_pointers(games_cache.slots.back());
    return true;
}

void append_e_drive_user_games_from_applist(::eka2l1::libretro::core_state &st,
                                            ::eka2l1::manager::packages *pkgs,
                                            std::size_t device_index,
                                            std::set<std::uint32_t> &added_app_uids,
                                            game_list_cache &games_cache) {
    auto *alserv = resolve_applist(st);
    if (!alserv) {
        return;
    }

    for (auto &reg : alserv->get_registerations()) {
        if (reg.land_drive != ::drive_e) {
            continue;
        }
        if (reg.caps.is_hidden) {
            continue;
        }
        if (is_reg_entry_probably_system_app(reg)) {
            continue;
        }

        const std::uint32_t uid = reg.mandatory_info.uid;
        if (uid == 0 || added_app_uids.find(uid) != added_app_uids.end()) {
            continue;
        }
        if (uid_has_removable_package(pkgs, uid)) {
            continue;
        }

        install_game_result_cache cache{};
        if (!fill_app_entry_from_registry(st, reg, cache)) {
            continue;
        }
        if (is_text_empty(cache.app_path)) {
            continue;
        }

        finalize_ngage_install_cache_paths(cache);

        game_slot_cache slot{};
        apply_install_cache_to_game_slot(cache, slot);
        slot.entry.app.is_user_installed = true;
        fill_compatible_device_into_game_slot(st, device_index, slot);
        added_app_uids.insert(uid);
        games_cache.slots.push_back(std::move(slot));
        finalize_game_slot_pointers(games_cache.slots.back());
    }
}

void clear_extension_caches_impl() {
    // Install/get list caches intentionally hold const char* returned to the
    // frontend. They must survive extension_engine_guard teardown (install_rom_ex
    // copies result.device by value; string pointers point into these caches).
    g_devices_cache = {};
    g_games_cache = {};
    g_storage_dir_cache.clear();
    g_install_device_cache = {};
    g_install_game_cache = {};
}

} // namespace
} // namespace eka2l1::libretro

namespace eka2l1::libretro {

void clear_extension_caches() {
    clear_extension_caches_impl();
}

} // namespace eka2l1::libretro


// ===========================================================================
// Public C ABI — every entry point is logged in trace mode and short-circuits
// gracefully when the engine isn't initialised yet.
// ===========================================================================

using ::eka2l1::libretro::g_games_cache;
using ::eka2l1::libretro::g_devices_cache;
using ::eka2l1::libretro::g_engine_version_cache;
using ::eka2l1::libretro::g_storage_dir_cache;
using ::eka2l1::libretro::g_install_device_cache;
using ::eka2l1::libretro::g_install_game_cache;
using ::eka2l1::libretro::classify_game_install_path;
using ::eka2l1::libretro::path_ends_with_ci;
using ::eka2l1::libretro::collect_removable_package_keys;
using ::eka2l1::libretro::fill_app_entry_for_uid;
using ::eka2l1::libretro::fill_app_entry_for_uid_across_devices;
using ::eka2l1::libretro::fill_app_stub_from_package;
using ::eka2l1::libretro::fill_install_game_packages;
using ::eka2l1::libretro::fill_installed_device_result;
using ::eka2l1::libretro::find_newest_user_app_uid;
using ::eka2l1::libretro::map_dev_err;
using ::eka2l1::libretro::map_ngage_game_card_err;
using ::eka2l1::libretro::log_ngage_game_card_err;
using ::eka2l1::libretro::read_device_default_screen;
using ::eka2l1::libretro::apply_symbian_version_to_entry;
using ::eka2l1::libretro::find_device_by_firmware_code;
using ::eka2l1::libretro::decode_app_icon_png;
using ::eka2l1::libretro::fill_packages_for_uid;
using ::eka2l1::libretro::parse_sis_install_metadata;
using ::eka2l1::libretro::map_package_install_result;
using ::eka2l1::libretro::package_has_materialized_files;
using ::eka2l1::libretro::purge_orphan_package_if_needed;
using ::eka2l1::libretro::purge_stale_removable_packages;
using ::eka2l1::libretro::read_sis_primary_uid;
using ::eka2l1::libretro::refresh_applist_registries;
using ::eka2l1::libretro::activate_firmware_profile;
using ::eka2l1::libretro::sis_payload_stats;
using ::eka2l1::libretro::sis_type_label;
using ::eka2l1::libretro::uninstall_package_uid;
using ::eka2l1::libretro::fill_install_game_app_metadata;
using ::eka2l1::libretro::fill_game_slot_app_metadata;
using ::eka2l1::libretro::collect_game_uids;
using ::eka2l1::libretro::collect_bound_user_game_groups;
using ::eka2l1::libretro::is_text_empty;
using ::eka2l1::libretro::game_slot_cache;
using ::eka2l1::libretro::resolve_applist;
using ::eka2l1::libretro::is_reg_entry_probably_system_app;
using ::eka2l1::libretro::fill_app_entry_for_uid;
using ::eka2l1::libretro::apply_install_cache_to_game_slot;
using ::eka2l1::libretro::fill_compatible_device_into_game_slot;
using ::eka2l1::libretro::fill_packages_for_keys;
using ::eka2l1::libretro::diff_new_package_keys;
using ::eka2l1::libretro::has_firmware_matching_sis_type;
using ::eka2l1::libretro::parse_old_sis_install_identity;
using ::eka2l1::libretro::bind_new_sis_install_result;
using ::eka2l1::libretro::bind_old_sis_install_result;
using ::eka2l1::libretro::bind_ngage_card_install_result;
using ::eka2l1::libretro::append_ngage_card_user_game;
using ::eka2l1::libretro::fill_app_entry_from_registry;
using ::eka2l1::libretro::collect_old_sis_bind_package_candidates;
using ::eka2l1::libretro::any_package_keys_have_materialized_files;
using ::eka2l1::libretro::uninstall_new_packages;
using ::eka2l1::libretro::finalize_game_slot_pointers;
using ::eka2l1::libretro::copy_install_game_result;
using ::eka2l1::libretro::install_game_result_cache;
using ::eka2l1::libretro::package_key;

extern "C" {

LIBRETRO_EKA2L1_API unsigned retro_eka2l1_extension_version(void) {
    return RETRO_EKA2L1_EXTENSION_VERSION;
}

LIBRETRO_EKA2L1_API void retro_eka2l1_set_storage_paths(const char *system_dir,
                                                        const char *save_dir) {
    auto &st = ::eka2l1::libretro::state();
    std::lock_guard<std::mutex> guard(st.lock);
    if (system_dir) {
        st.system_dir = system_dir;
    }
    if (save_dir) {
        st.save_dir = save_dir;
    }
}

LIBRETRO_EKA2L1_API const char *retro_eka2l1_get_storage_dir(void) {
    auto &st = ::eka2l1::libretro::state();
    if (st.config && !st.config->storage.empty()) {
        g_storage_dir_cache = st.config->storage;
    } else if (!st.system_dir.empty() || !st.save_dir.empty()) {
        g_storage_dir_cache = ::eka2l1::libretro::resolve_storage_dir(st.system_dir, st.save_dir);
    } else {
        g_storage_dir_cache.clear();
    }
    return g_storage_dir_cache.c_str();
}

LIBRETRO_EKA2L1_API const char *retro_eka2l1_get_engine_version(void) {
    if (g_engine_version_cache.empty()) {
        g_engine_version_cache = "EKA2L1-libretro 0.0.1 (engine git)";
    }
    return g_engine_version_cache.c_str();
}

LIBRETRO_EKA2L1_API void retro_eka2l1_shutdown_engine(void) {
    ::eka2l1::libretro::extension_shutdown_idle_engine();
}

// ---- Devices -------------------------------------------------------------

LIBRETRO_EKA2L1_API const retro_eka2l1_device_entry *
retro_eka2l1_get_devices(uint32_t *out_count) {
    g_devices_cache.entries.clear();
    g_devices_cache.firmware_codes.clear();
    g_devices_cache.manufacturers.clear();
    g_devices_cache.models.clear();
    g_devices_cache.symbian_platforms.clear();

    ::eka2l1::libretro::extension_engine_guard guard(
        ::eka2l1::libretro::ENGINE_NEED_STAGE_ONE);
    if (!guard.ok()) {
        if (out_count) *out_count = 0;
        return nullptr;
    }

    auto &st = ::eka2l1::libretro::state();
    auto *mngr = st.symsys->get_device_manager();
    if (!mngr) {
        if (out_count) *out_count = 0;
        return nullptr;
    }

    const std::string &storage =
        (st.config && !st.config->storage.empty())
            ? st.config->storage
            : ::eka2l1::libretro::resolve_storage_dir(st.system_dir, st.save_dir);

    auto &devs = mngr->get_devices();
    g_devices_cache.entries.reserve(devs.size());
    g_devices_cache.firmware_codes.reserve(devs.size());
    g_devices_cache.manufacturers.reserve(devs.size());
    g_devices_cache.models.reserve(devs.size());
    g_devices_cache.symbian_platforms.reserve(devs.size());

    for (std::size_t i = 0; i < devs.size(); ++i) {
        g_devices_cache.firmware_codes.push_back(devs[i].firmware_code);
        g_devices_cache.manufacturers.push_back(devs[i].manufacturer);
        g_devices_cache.models.push_back(devs[i].model);
        g_devices_cache.symbian_platforms.emplace_back();

        const auto scr = read_device_default_screen(storage, devs[i]);

        retro_eka2l1_device_entry e{};
        e.index         = static_cast<uint32_t>(i);
        e.epoc_version  = static_cast<uint32_t>(devs[i].ver);
        e.machine_uid   = devs[i].machine_uid;
        e.firmware_code = g_devices_cache.firmware_codes.back().c_str();
        e.manufacturer  = g_devices_cache.manufacturers.back().c_str();
        e.model         = g_devices_cache.models.back().c_str();
        apply_symbian_version_to_entry(e, devs[i].ver,
            g_devices_cache.symbian_platforms.back());
        e.screen_width  = scr.width;
        e.screen_height = scr.height;
        g_devices_cache.entries.push_back(e);
    }

    if (out_count) *out_count = static_cast<uint32_t>(g_devices_cache.entries.size());
    return g_devices_cache.entries.empty() ? nullptr : g_devices_cache.entries.data();
}

LIBRETRO_EKA2L1_API uint32_t retro_eka2l1_get_current_device(void) {
    ::eka2l1::libretro::extension_engine_guard guard(
        ::eka2l1::libretro::ENGINE_NEED_STAGE_ONE);
    if (!guard.ok()) {
        return 0;
    }
    auto &st = ::eka2l1::libretro::state();
    return (st.config) ? st.config->device : 0;
}

LIBRETRO_EKA2L1_API bool retro_eka2l1_set_current_device(uint32_t index, bool permanent) {
    ::eka2l1::libretro::extension_engine_guard guard(
        ::eka2l1::libretro::ENGINE_NEED_STAGE_ONE);
    if (!guard.ok()) {
        return false;
    }
    auto &st = ::eka2l1::libretro::state();
    if (!st.symsys || !st.config) return false;
    auto *mngr = st.symsys->get_device_manager();
    if (!mngr || index >= mngr->get_devices().size()) return false;

    if (permanent) {
        st.config->device = index;
        st.config->serialize();
        mngr->set_current(static_cast<std::uint8_t>(index));
    } else {
        st.symsys->set_device(static_cast<std::uint8_t>(index));
    }
    return true;
}

LIBRETRO_EKA2L1_API void retro_eka2l1_rescan_devices(void) {
    ::eka2l1::libretro::extension_engine_guard guard(
        ::eka2l1::libretro::ENGINE_NEED_STAGE_ONE);
    if (!guard.ok()) {
        return;
    }
    auto &st = ::eka2l1::libretro::state();
    if (st.symsys) {
        st.symsys->rescan_devices(::drive_z);
    }
}

LIBRETRO_EKA2L1_API bool retro_eka2l1_uninstall_rom(const char *firmware_code) {
    if (!firmware_code || !firmware_code[0]) {
        return false;
    }

    ::eka2l1::libretro::extension_engine_guard guard(
        ::eka2l1::libretro::ENGINE_NEED_STAGE_ONE);
    if (!guard.ok()) {
        return false;
    }

    auto &st = ::eka2l1::libretro::state();
    if (st.game_loaded || !st.symsys || !st.config) {
        return false;
    }

    auto *mngr = st.symsys->get_device_manager();
    if (!mngr) {
        return false;
    }

    std::size_t device_index = 0;
    const ::eka2l1::device *dvc =
        find_device_by_firmware_code(mngr, firmware_code, &device_index);
    if (!dvc) {
        return false;
    }

    const std::string &canonical_code = dvc->firmware_code;
    const std::string code_lower = ::eka2l1::common::lowercase_string(canonical_code);
    const std::string &storage = st.config->storage;

    const std::string z_path =
        ::eka2l1::add_path(storage, ::eka2l1::add_path("drives/z", code_lower + "/"));
    const std::string rom_path =
        ::eka2l1::add_path(storage, ::eka2l1::add_path("roms", code_lower + "/"));

    if (::eka2l1::common::exists(z_path) &&
        !::eka2l1::common::delete_folder(z_path)) {
        EKA2L1_LR_LOG(RETRO_LOG_ERROR,
            "[eka2l1-lr] uninstall_rom: failed to remove Z: firmware tree at %s\n",
            z_path.c_str());
        return false;
    }

    if (::eka2l1::common::exists(rom_path) &&
        !::eka2l1::common::delete_folder(rom_path)) {
        EKA2L1_LR_LOG(RETRO_LOG_ERROR,
            "[eka2l1-lr] uninstall_rom: failed to remove ROM folder at %s\n",
            rom_path.c_str());
        return false;
    }

    const std::size_t deleted_index = device_index;
    const std::uint8_t prev_config_device = st.config->device;

    if (!mngr->delete_device(canonical_code)) {
        return false;
    }

    if (mngr->get_devices().empty()) {
        st.config->device = 0;
    } else if (prev_config_device > deleted_index) {
        st.config->device = static_cast<std::uint8_t>(prev_config_device - 1);
    } else if (prev_config_device == deleted_index) {
        const std::int32_t cur = mngr->get_current_index();
        st.config->device = (cur >= 0)
            ? static_cast<std::uint8_t>(cur)
            : static_cast<std::uint8_t>(mngr->get_devices().size() - 1);
    }

    st.config->serialize();

    if (!mngr->get_devices().empty()) {
        mngr->set_current(st.config->device);
        st.symsys->set_device(st.config->device);
    }

    return true;
}

// ---- Games ---------------------------------------------------------------

LIBRETRO_EKA2L1_API const retro_eka2l1_game_entry *
retro_eka2l1_get_games(uint32_t device_index, uint32_t app_kinds, uint32_t *out_count) {
    g_games_cache.entries.clear();
    g_games_cache.slots.clear();

    ::eka2l1::libretro::extension_engine_guard guard(
        ::eka2l1::libretro::ENGINE_NEED_STAGE_TWO);
    if (!guard.ok()) {
        if (out_count) {
            *out_count = 0;
        }
        return nullptr;
    }

    auto &st = ::eka2l1::libretro::state();
    if (!st.symsys || !st.config) {
        if (out_count) {
            *out_count = 0;
        }
        return nullptr;
    }

    auto *dvc = st.symsys->get_device_manager();
    if (!dvc || device_index >= dvc->total()) {
        if (out_count) {
            *out_count = 0;
        }
        return nullptr;
    }

    const std::uint8_t saved_device = static_cast<std::uint8_t>(st.config->device);
    if (!activate_firmware_profile(st, device_index)) {
        if (out_count) {
            *out_count = 0;
        }
        return nullptr;
    }

    auto *pkgs = st.symsys->get_packages();
    {
        const auto &devs = dvc->get_devices();
    }

    purge_stale_removable_packages(st);

    std::uint32_t kinds = app_kinds;
    if (kinds == 0) {
        kinds = RETRO_EKA2L1_APP_KIND_USER;
    } else if (kinds == RETRO_EKA2L1_APP_KIND_ALL) {
        kinds = RETRO_EKA2L1_APP_KIND_SYSTEM |
                RETRO_EKA2L1_APP_KIND_FIRMWARE |
                RETRO_EKA2L1_APP_KIND_USER;
    }

    const bool want_system   = (kinds & RETRO_EKA2L1_APP_KIND_SYSTEM) != 0;
    const bool want_firmware = (kinds & RETRO_EKA2L1_APP_KIND_FIRMWARE) != 0;
    const bool want_user     = (kinds & RETRO_EKA2L1_APP_KIND_USER) != 0;

    std::set<std::uint32_t> added_app_uids;

    if (want_user) {
        const auto bound_groups = collect_bound_user_game_groups(st, pkgs);
        g_games_cache.slots.reserve(bound_groups.size());
        for (const auto &group : bound_groups) {
            install_game_result_cache cache{};
            if (!fill_user_game_app_metadata(st, pkgs, group.app_uid, group.package_keys,
                    device_index, cache)) {
                continue;
            }
            if (group.package_keys.empty()) {
                continue;
            }

            pkgs = st.symsys->get_packages();
            game_slot_cache slot{};
            apply_install_cache_to_game_slot(cache, slot);
            slot.entry.app.is_user_installed = true;
            fill_packages_for_keys(pkgs, group.package_keys, slot);
            if (slot.packages.empty()) {
                continue;
            }
            apply_slot_package_name_caption_fallback(slot);
            fill_compatible_device_into_game_slot(st, device_index, slot);
            added_app_uids.insert(group.app_uid);
            g_games_cache.slots.push_back(std::move(slot));
            finalize_game_slot_pointers(g_games_cache.slots.back());
        }

        // N-Gage 1.0 card dumps land on E: without SIS package registry rows.
        append_ngage_card_user_game(st, device_index, added_app_uids, g_games_cache);
        append_e_drive_user_games_from_applist(st, pkgs, device_index, added_app_uids, g_games_cache);
    }

    if (want_system || want_firmware) {
        const std::set<std::uint32_t> uids = collect_game_uids(st, pkgs, app_kinds);
        for (const std::uint32_t uid : uids) {
            if (added_app_uids.find(uid) != added_app_uids.end()) {
                continue;
            }

            game_slot_cache slot{};
            fill_packages_for_uid(pkgs, uid, slot);
            fill_game_slot_app_metadata(st, pkgs, uid, slot, /*refresh_applist=*/false);
            if (is_text_empty(slot.app_path)) {
                continue;
            }
            fill_compatible_device_into_game_slot(st, device_index, slot);
            g_games_cache.slots.push_back(std::move(slot));
            finalize_game_slot_pointers(g_games_cache.slots.back());
        }
    }

    if (saved_device < dvc->total()) {
        st.symsys->set_device(saved_device);
    }

    g_games_cache.entries.reserve(g_games_cache.slots.size());
    for (auto &slot : g_games_cache.slots) {
        // slots may have reallocated since finalize_game_slot_pointers was last
        // called; refresh c_str pointers before copying into entries.
        finalize_game_slot_pointers(slot);
        g_games_cache.entries.push_back(slot.entry);
    }

    if (out_count) {
        *out_count = static_cast<uint32_t>(g_games_cache.entries.size());
    }
    return g_games_cache.entries.empty() ? nullptr : g_games_cache.entries.data();
}

LIBRETRO_EKA2L1_API bool retro_eka2l1_uninstall_package(uint32_t uid, int32_t index) {
    ::eka2l1::libretro::extension_engine_guard guard(
        ::eka2l1::libretro::ENGINE_NEED_STAGE_TWO);
    if (!guard.ok()) {
        return false;
    }
    auto &st = ::eka2l1::libretro::state();
    auto *pkgs = st.symsys->get_packages();
    if (!pkgs) {
        return false;
    }
    auto *obj = pkgs->package(static_cast<::eka2l1::manager::uid>(uid), index);
    if (!obj) {
        return false;
    }
    const bool ok = pkgs->uninstall_package(*obj);
    if (ok) {
        refresh_applist_registries(st);
        pkgs->reload_registries();
        purge_stale_removable_packages(st);
    }
    return ok;
}

// ---- Installation --------------------------------------------------------

LIBRETRO_EKA2L1_API bool retro_eka2l1_rom_needs_rpkg(const char *rom_path) {
    if (!rom_path) return false;
    return ::eka2l1::loader::should_install_requires_additional_rpkg(rom_path);
}

LIBRETRO_EKA2L1_API enum retro_eka2l1_install_error
retro_eka2l1_install_rom_ex(const char *rom_path, const char *rpkg_path,
                           retro_eka2l1_install_device_result *out) {
    g_install_device_cache = {};
    if (out) {
        *out = g_install_device_cache.result;
    }

    ::eka2l1::libretro::extension_engine_guard guard(
        ::eka2l1::libretro::ENGINE_NEED_STAGE_ONE);
    if (!guard.ok()) {
        const auto err = RETRO_EKA2L1_INSTALL_NOT_INITIALISED;
        if (out) out->error = err;
        return err;
    }

    auto &st = ::eka2l1::libretro::state();
    auto *mngr = st.symsys->get_device_manager();
    if (!mngr) {
        const auto err = RETRO_EKA2L1_INSTALL_NOT_INITIALISED;
        if (out) out->error = err;
        return err;
    }

    const std::size_t prev_device_count = mngr->get_devices().size();
    const std::string &storage = st.config->storage;
    const std::string root_c   = ::eka2l1::add_path(storage, "drives/c/");
    const std::string root_e   = ::eka2l1::add_path(storage, "drives/e/");
    const std::string root_z   = ::eka2l1::add_path(storage, "drives/z/");
    const std::string rom_resident = ::eka2l1::add_path(storage, "roms/");
    ::eka2l1::common::create_directories(rom_resident);

    ::eka2l1::device_installation_error err = ::eka2l1::device_installation_general_failure;
    std::string installed_firmware_code;

    if (rpkg_path && rpkg_path[0]) {
        err = ::eka2l1::loader::install_rpkg(mngr, rpkg_path, root_z,
                                             installed_firmware_code, nullptr, nullptr);
        if (err == ::eka2l1::device_installation_none && rom_path && rom_path[0]) {
            const std::string rom_dir = ::eka2l1::add_path(storage,
                ::eka2l1::add_path("roms", installed_firmware_code + "\\"));
            ::eka2l1::common::create_directories(rom_dir);
            if (!::eka2l1::common::copy_file(rom_path,
                    ::eka2l1::add_path(rom_dir, "SYM.ROM"), true)) {
                err = ::eka2l1::device_installation_rom_fail_to_copy;
            }
        }
    } else if (rom_path && rom_path[0]) {
        if (path_ends_with_ci(rom_path, ".vpl")) {
            err = ::eka2l1::install_firmware(mngr, rom_path, root_c, root_e, root_z,
                rom_resident,
                /*choose=*/[](const std::vector<std::string> &) { return 0; },
                /*progress=*/nullptr, /*cancel=*/nullptr);
        } else if (::eka2l1::loader::should_install_requires_additional_rpkg(rom_path)) {
            EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                "[eka2l1-lr] install_rom_ex: SYM.ROM requires an RPKG dump — pass rpkg_path "
                "(retro_eka2l1_rom_needs_rpkg returned true)\n");
            err = ::eka2l1::device_installation_general_failure;
        } else {
            err = ::eka2l1::loader::install_rom(mngr, rom_path, rom_resident, root_z,
                nullptr, nullptr);
        }
    } else {
        const auto mapped = RETRO_EKA2L1_INSTALL_NOT_EXIST;
        if (out) out->error = mapped;
        return mapped;
    }

    const enum retro_eka2l1_install_error mapped = map_dev_err(err);
    if (out) {
        out->error = mapped;
    }
    if (mapped != RETRO_EKA2L1_INSTALL_OK) {
        return mapped;
    }

    mngr->save_devices();

    if (out) {
        const std::string *fw_match =
            installed_firmware_code.empty() ? nullptr : &installed_firmware_code;
        if (fill_installed_device_result(st, prev_device_count, fw_match)) {
            *out = g_install_device_cache.result;
            out->error = mapped;
        } else {
            EKA2L1_LR_LOG(RETRO_LOG_WARN,
                "[eka2l1-lr] install_rom_ex: firmware installed but device metadata unavailable\n");
        }
    }
    return mapped;
}

LIBRETRO_EKA2L1_API enum retro_eka2l1_install_error
retro_eka2l1_install_game(const char *path, retro_eka2l1_install_game_result *out) {
    g_install_game_cache = {};
    copy_install_game_result(out);

    bool is_ngage_folder = false;
    if (!classify_game_install_path(path, is_ngage_folder)) {
        const auto err = RETRO_EKA2L1_INSTALL_NOT_EXIST;
        if (out) out->error = err;
        return err;
    }

    ::eka2l1::libretro::extension_engine_guard guard(
        ::eka2l1::libretro::ENGINE_NEED_STAGE_TWO);
    if (!guard.ok()) {
        const auto err = RETRO_EKA2L1_INSTALL_NOT_INITIALISED;
        if (out) out->error = err;
        return err;
    }

    auto &st = ::eka2l1::libretro::state();
    const std::string path_str(path);

    enum retro_eka2l1_install_error mapped = RETRO_EKA2L1_INSTALL_GENERAL_FAILURE;
    if (is_ngage_folder) {
        ::eka2l1::apa_app_registry installed_reg;
        const auto rc = st.symsys->install_ngage_game_card(path,
            /*name_cb=*/nullptr, /*progress_cb=*/nullptr, &installed_reg);
        mapped = map_ngage_game_card_err(rc);
        if (mapped != RETRO_EKA2L1_INSTALL_OK) {
            log_ngage_game_card_err(path, rc);
            if (out) {
                out->error = mapped;
            }
            return mapped;
        }

        g_install_game_cache = {};
        if (!bind_ngage_card_install_result(st, g_install_game_cache, &installed_reg)) {
            EKA2L1_LR_LOG(RETRO_LOG_WARN,
                "[eka2l1-lr] install_game: N-Gage card installed on E: but AppList "
                "metadata is incomplete — launch via uid may still work after rescan\n");
            g_install_game_cache.result.error = RETRO_EKA2L1_INSTALL_OK;
            g_install_game_cache.result.app.is_user_installed = true;
        }
        copy_install_game_result(out);
        return RETRO_EKA2L1_INSTALL_OK;
    } else {
        if (!::eka2l1::common::exists(path_str)) {
            mapped = RETRO_EKA2L1_INSTALL_NOT_EXIST;
            EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                "[eka2l1-lr] install_game: SIS path does not exist: %s\n", path);
            if (out) {
                out->error = mapped;
            }
            return mapped;
        }

        const auto sis_ver = ::eka2l1::loader::identify_sis_type(path_str);
        if (!sis_ver) {
            mapped = RETRO_EKA2L1_INSTALL_INVALID_PACKAGE;
            EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                "[eka2l1-lr] install_game: not a recognizable SIS/SISX: %s\n", path);
            if (out) {
                out->error = mapped;
            }
            return mapped;
        }

        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] install_game: SIS type=%s size=%zu path=%s\n",
            sis_type_label(*sis_ver),
            static_cast<std::size_t>(::eka2l1::common::file_size(path_str)),
            path);

        if (*sis_ver == ::eka2l1::loader::sis_type_new_stub) {
            mapped = RETRO_EKA2L1_INSTALL_INVALID_PACKAGE;
            EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                "[eka2l1-lr] install_game: stub SIS has no embedded payload — need the full .sis/.sisx\n");
            if (out) {
                out->error = mapped;
            }
            return mapped;
        }

        sis_payload_stats payload{};
        if (*sis_ver != ::eka2l1::loader::sis_type_old && parse_sis_install_metadata(path_str, payload)) {
            EKA2L1_LR_LOG(RETRO_LOG_INFO,
                "[eka2l1-lr] install_game: SIS payload install_files=%zu data_unit_blocks=%zu payload_blobs=%zu uid=0x%08X\n",
                payload.install_files, payload.data_unit_blocks, payload.payload_blobs, payload.primary_uid);
            if (payload.install_files != 0 && payload.payload_blobs == 0) {
                mapped = RETRO_EKA2L1_INSTALL_INVALID_PACKAGE;
                EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                    "[eka2l1-lr] install_game: SIS lists %zu file(s) but contains no extractable "
                    "payload — use the full .sis/.sisx, not a SmartInstaller stub\n",
                    payload.install_files);
                if (out) {
                    out->error = mapped;
                }
                return mapped;
            }
        }

        const std::uint32_t expected_uid = payload.primary_uid != 0
            ? payload.primary_uid
            : read_sis_primary_uid(path_str);
        const bool is_new_sis = *sis_ver == ::eka2l1::loader::sis_type_new;

        auto *dvc_mngr = st.symsys ? st.symsys->get_device_manager() : nullptr;
        if (!dvc_mngr || dvc_mngr->get_devices().empty()) {
            mapped = RETRO_EKA2L1_INSTALL_UNSUPPORTED_FIRMWARE;
            if (out) {
                out->error = mapped;
            }
            return mapped;
        }

        const auto &devices = dvc_mngr->get_devices();
        if (!has_firmware_matching_sis_type(devices, is_new_sis)) {
            EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                "[eka2l1-lr] install_game: no %s firmware profile installed\n",
                is_new_sis ? "EKA2/new" : "EKA1/legacy");
            mapped = RETRO_EKA2L1_INSTALL_UNSUPPORTED_FIRMWARE;
            if (out) {
                out->error = mapped;
            }
            return mapped;
        }

        std::uint32_t package_uid = 0;
        std::uint32_t app_uid = 0;
        std::u16string launch_hint;

        if (is_new_sis) {
            package_uid = expected_uid;
            app_uid = expected_uid;
            if (package_uid == 0) {
                mapped = RETRO_EKA2L1_INSTALL_INVALID_PACKAGE;
                if (out) {
                    out->error = mapped;
                }
                return mapped;
            }
        } else if (!parse_old_sis_install_identity(path_str, package_uid, launch_hint)) {
            mapped = RETRO_EKA2L1_INSTALL_INVALID_PACKAGE;
            EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                "[eka2l1-lr] install_game: failed to parse legacy SIS identity: %s\n", path);
            if (out) {
                out->error = mapped;
            }
            return mapped;
        }

        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] install_game: plan package_uid=0x%08X app_uid=0x%08X launch_hint=%s\n",
            package_uid,
            is_new_sis ? app_uid : 0U,
            launch_hint.empty()
                ? "(none)"
                : ::eka2l1::common::ucs2_to_utf8(launch_hint).c_str());

        purge_orphan_package_if_needed(st.symsys.get(), package_uid);
        bool retried_after_orphan_cleanup = false;

        for (;;) {
            ::eka2l1::manager::packages *pkgs =
                st.symsys ? st.symsys->get_packages() : nullptr;
            const auto packages_before = collect_removable_package_keys(pkgs);

            ::drive_number drv = ::drive_e;
            if (st.symsys->is_s80_device_active()) {
                drv = ::drive_d;
            }

            EKA2L1_LR_LOG(RETRO_LOG_INFO,
                "[eka2l1-lr] install_game: running install_package on drive %c (device=%u storage=%s)\n",
                static_cast<char>('A' + static_cast<int>(drv)),
                st.config ? st.config->device : 0,
                st.config ? st.config->storage.c_str() : "?");

            const std::u16string upath = ::eka2l1::common::utf8_to_ucs2(path);
            const auto rc = static_cast<::eka2l1::package::installation_result>(
                st.symsys->install_package(upath, drv));
            mapped = map_package_install_result(rc);
            if (out) {
                out->error = mapped;
            }
            if (mapped != RETRO_EKA2L1_INSTALL_OK) {
                return mapped;
            }

            pkgs = st.symsys ? st.symsys->get_packages() : nullptr;
            const std::set<package_key> new_packages =
                diff_new_package_keys(packages_before, pkgs);
            const bool fresh_install = !new_packages.empty();

            if (fresh_install) {
                const bool files_materialized =
                    any_package_keys_have_materialized_files(st.symsys.get(), new_packages) ||
                    package_has_materialized_files(st.symsys.get(), package_uid);
                if (!files_materialized) {
                    if (!retried_after_orphan_cleanup) {
                        EKA2L1_LR_LOG(RETRO_LOG_WARN,
                            "[eka2l1-lr] install_game: removing orphan package registry for "
                            "newly added package(s) (no materialized files on C/D/E) and retrying install\n");
                        uninstall_new_packages(st.symsys.get(), pkgs, packages_before);
                        retried_after_orphan_cleanup = true;
                        continue;
                    }

                    EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                        "[eka2l1-lr] install_game: newly registered package(s) have no files on "
                        "Symbian storage (C/D/E) — SIS payload was not extracted\n");
                    uninstall_new_packages(st.symsys.get(), pkgs, packages_before);
                    mapped = RETRO_EKA2L1_INSTALL_GENERAL_FAILURE;
                    g_install_game_cache = {};
                    g_install_game_cache.result.error = mapped;
                    copy_install_game_result(out);
                    return mapped;
                }
            }

            pkgs = st.symsys ? st.symsys->get_packages() : nullptr;
            refresh_applist_registries(st);
            pkgs = st.symsys ? st.symsys->get_packages() : nullptr;
            const std::vector<package_key> old_sis_bind_candidates = is_new_sis
                ? std::vector<package_key>{}
                : collect_old_sis_bind_package_candidates(pkgs, new_packages, package_uid,
                    launch_hint);
            if (!is_new_sis && !old_sis_bind_candidates.empty()) {
                EKA2L1_LR_LOG(RETRO_LOG_INFO,
                    "[eka2l1-lr] install_game: old SIS bind candidates=%zu (parsed package_uid=0x%08X, "
                    "new_packages=%zu)\n",
                    old_sis_bind_candidates.size(),
                    package_uid,
                    new_packages.size());
            }

            std::size_t compatible_device = 0;
            std::uint32_t bound_app_uid = app_uid;
            const bool bound = is_new_sis
                ? bind_new_sis_install_result(st, app_uid, package_uid, g_install_game_cache,
                    compatible_device, bound_app_uid)
                : bind_old_sis_install_result(st, launch_hint, old_sis_bind_candidates,
                    g_install_game_cache, compatible_device, bound_app_uid);

            if (bound) {
                EKA2L1_LR_LOG(RETRO_LOG_INFO,
                    "[eka2l1-lr] install_game: launch UID 0x%08X ready on device %zu (app_path=%s)\n",
                    bound_app_uid, compatible_device, g_install_game_cache.app_path.c_str());
                mapped = RETRO_EKA2L1_INSTALL_OK;
                break;
            }

            if (!fresh_install) {
                mapped = RETRO_EKA2L1_INSTALL_ALREADY_EXIST;
                g_install_game_cache.result.error = mapped;
                copy_install_game_result(out);
                EKA2L1_LR_LOG(RETRO_LOG_WARN,
                    "[eka2l1-lr] install_game: package already registered but metadata lookup failed\n");
                return mapped;
            }

            EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                "[eka2l1-lr] install_game: installed package 0x%08X but no eligible firmware "
                "profile exposes launch metadata — rolling back install\n",
                package_uid);
            uninstall_new_packages(st.symsys.get(), pkgs, packages_before);
            mapped = RETRO_EKA2L1_INSTALL_UNSUPPORTED_FIRMWARE;
            g_install_game_cache = {};
            g_install_game_cache.result.error = mapped;
            copy_install_game_result(out);
            return mapped;
        }
    }

    g_install_game_cache.result.error = mapped;
    if (mapped == RETRO_EKA2L1_INSTALL_OK) {
        g_install_game_cache.result.app.is_user_installed = true;
    }
    copy_install_game_result(out);
    return mapped;
}

// ---- Launch --------------------------------------------------------------

LIBRETRO_EKA2L1_API bool retro_eka2l1_launch_app(uint32_t uid) {
    ::eka2l1::libretro::extension_engine_guard guard(
        ::eka2l1::libretro::ENGINE_NEED_STAGE_TWO);
    if (!guard.ok()) {
        return false;
    }

    auto &st = ::eka2l1::libretro::state();
    auto *alserv = resolve_applist(st);
    if (!alserv) return false;

    auto *reg = alserv->get_registration(uid);
    if (!reg) return false;

    ::eka2l1::epoc::apa::command_line cmd;
    cmd.launch_cmd_ = ::eka2l1::epoc::apa::command_create;

    auto *kern = st.symsys->get_kernel_system();
    if (kern) kern->lock();
    const bool ok = alserv->launch_app(*reg, cmd, /*thread_id=*/nullptr, [](auto *pr) {
        ::eka2l1::libretro::notify_guest_app_process_exit(pr);
    });
    if (kern) kern->unlock();

    // App is running — keep the engine up for retro_run; do not tear down the
    // extension bootstrap session underneath a launched process.
    if (ok) {
        st.extension_session_owned = false;
        st.extension_session_refs = 0;
        ::eka2l1::libretro::mark_guest_app_launched(uid);
    }
    return ok;
}

} // extern "C"
