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
#include "libretro_paths.h"

#include <common/cvt.h>
#include <common/fileutils.h>
#include <common/path.h>
#include <common/types.h>
#include <config/config.h>
// `vfs/vfs.h` must precede `kernel/kernel.h` and `applist.h` — they reference
// `symfile` and `drive_action` from this header without including it.
#include <vfs/vfs.h>
#include <kernel/kernel.h>
#include <package/manager.h>
#include <package/registry.h>
#include <services/applist/applist.h>
#include <system/devices.h>
#include <system/epoc.h>
#include <system/installation/common.h>
#include <system/installation/firmware.h>
#include <system/installation/rpkg.h>
#include <utils/apacmd.h>

#include <algorithm>
#include <cstring>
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
};

struct app_list_cache {
    std::vector<retro_eka2l1_app_entry> entries;
    std::vector<std::string> short_caps;
    std::vector<std::string> long_caps;
};

struct package_list_cache {
    std::vector<retro_eka2l1_package_entry> entries;
    std::vector<std::string> package_names;
    std::vector<std::string> vendor_names;
};

device_list_cache  g_devices_cache;
app_list_cache     g_apps_cache;
package_list_cache g_packages_cache;
std::string        g_storage_dir_cache;
std::string        g_engine_version_cache;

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

// `system_apps` filter, identical to launcher.cpp.
constexpr std::uint32_t WARE_APP_UID_START = 0x10300000;
bool is_reg_entry_probably_system_app(const ::eka2l1::apa_app_registry &reg) {
    return ((reg.land_drive == ::drive_z) &&
            (reg.mandatory_info.uid < WARE_APP_UID_START));
}

} // namespace
} // namespace eka2l1::libretro


// ===========================================================================
// Public C ABI — every entry point is logged in trace mode and short-circuits
// gracefully when the engine isn't initialised yet.
// ===========================================================================

using ::eka2l1::libretro::g_apps_cache;
using ::eka2l1::libretro::g_devices_cache;
using ::eka2l1::libretro::g_engine_version_cache;
using ::eka2l1::libretro::g_packages_cache;
using ::eka2l1::libretro::g_storage_dir_cache;
using ::eka2l1::libretro::map_dev_err;
using ::eka2l1::libretro::resolve_applist;
using ::eka2l1::libretro::is_reg_entry_probably_system_app;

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

// ---- Devices -------------------------------------------------------------

LIBRETRO_EKA2L1_API const retro_eka2l1_device_entry *
retro_eka2l1_get_devices(uint32_t *out_count) {
    g_devices_cache.entries.clear();
    g_devices_cache.firmware_codes.clear();
    g_devices_cache.manufacturers.clear();
    g_devices_cache.models.clear();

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

    auto &devs = mngr->get_devices();
    g_devices_cache.entries.reserve(devs.size());
    g_devices_cache.firmware_codes.reserve(devs.size());
    g_devices_cache.manufacturers.reserve(devs.size());
    g_devices_cache.models.reserve(devs.size());

    for (std::size_t i = 0; i < devs.size(); ++i) {
        g_devices_cache.firmware_codes.push_back(devs[i].firmware_code);
        g_devices_cache.manufacturers.push_back(devs[i].manufacturer);
        g_devices_cache.models.push_back(devs[i].model);

        retro_eka2l1_device_entry e{};
        e.index         = static_cast<uint32_t>(i);
        e.epoc_version  = static_cast<uint32_t>(devs[i].ver);
        e.machine_uid   = devs[i].machine_uid;
        e.firmware_code = g_devices_cache.firmware_codes.back().c_str();
        e.manufacturer  = g_devices_cache.manufacturers.back().c_str();
        e.model         = g_devices_cache.models.back().c_str();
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

// ---- Apps ----------------------------------------------------------------

LIBRETRO_EKA2L1_API const retro_eka2l1_app_entry *
retro_eka2l1_get_apps(uint32_t *out_count) {
    g_apps_cache.entries.clear();
    g_apps_cache.short_caps.clear();
    g_apps_cache.long_caps.clear();

    ::eka2l1::libretro::extension_engine_guard guard(
        ::eka2l1::libretro::ENGINE_NEED_STAGE_TWO);
    if (!guard.ok()) {
        if (out_count) *out_count = 0;
        return nullptr;
    }

    auto &st = ::eka2l1::libretro::state();
    auto *alserv = resolve_applist(st);
    if (!alserv) {
        if (out_count) *out_count = 0;
        return nullptr;
    }

    auto &regs = alserv->get_registerations();
    g_apps_cache.entries.reserve(regs.size());
    g_apps_cache.short_caps.reserve(regs.size());
    g_apps_cache.long_caps.reserve(regs.size());

    const bool hide_system_apps =
        st.config && st.config->hide_system_apps;

    for (auto &reg : regs) {
        const bool sys_app = is_reg_entry_probably_system_app(reg);
        if (hide_system_apps && sys_app) continue;
        if (reg.caps.is_hidden) continue;

        g_apps_cache.short_caps.push_back(
            ::eka2l1::common::ucs2_to_utf8(reg.mandatory_info.short_caption.to_std_string(nullptr)));
        g_apps_cache.long_caps.push_back(
            ::eka2l1::common::ucs2_to_utf8(reg.mandatory_info.long_caption.to_std_string(nullptr)));

        retro_eka2l1_app_entry e{};
        e.uid           = reg.mandatory_info.uid;
        e.short_caption = g_apps_cache.short_caps.back().c_str();
        e.long_caption  = g_apps_cache.long_caps.back().c_str();
        // drive_z = 25, drive_a = 0 ; convert to ascii letter.
        e.drive_letter  = static_cast<char>('a' + static_cast<int>(reg.land_drive));
        e.is_system_app = sys_app;
        e.is_hidden     = reg.caps.is_hidden;
        g_apps_cache.entries.push_back(e);
    }

    if (out_count) *out_count = static_cast<uint32_t>(g_apps_cache.entries.size());
    return g_apps_cache.entries.empty() ? nullptr : g_apps_cache.entries.data();
}

// ---- Packages ------------------------------------------------------------

LIBRETRO_EKA2L1_API const retro_eka2l1_package_entry *
retro_eka2l1_get_packages(uint32_t *out_count) {
    g_packages_cache.entries.clear();
    g_packages_cache.package_names.clear();
    g_packages_cache.vendor_names.clear();

    ::eka2l1::libretro::extension_engine_guard guard(
        ::eka2l1::libretro::ENGINE_NEED_STAGE_TWO);
    if (!guard.ok()) {
        if (out_count) *out_count = 0;
        return nullptr;
    }

    auto &st = ::eka2l1::libretro::state();
    auto *pkgs = st.symsys->get_packages();
    if (!pkgs) {
        if (out_count) *out_count = 0;
        return nullptr;
    }

    for (const auto &[uid_key, pkg] : *pkgs) {
        if (!pkg.is_removable) continue;
        g_packages_cache.package_names.push_back(::eka2l1::common::ucs2_to_utf8(pkg.package_name));
        g_packages_cache.vendor_names .push_back(::eka2l1::common::ucs2_to_utf8(pkg.vendor_name));

        retro_eka2l1_package_entry e{};
        e.uid          = pkg.uid;
        e.index        = pkg.index;
        e.package_name = g_packages_cache.package_names.back().c_str();
        e.vendor_name  = g_packages_cache.vendor_names.back().c_str();
        g_packages_cache.entries.push_back(e);
    }
    if (out_count) *out_count = static_cast<uint32_t>(g_packages_cache.entries.size());
    return g_packages_cache.entries.empty() ? nullptr : g_packages_cache.entries.data();
}

LIBRETRO_EKA2L1_API bool retro_eka2l1_uninstall_package(uint32_t uid, int32_t index) {
    ::eka2l1::libretro::extension_engine_guard guard(
        ::eka2l1::libretro::ENGINE_NEED_STAGE_TWO);
    if (!guard.ok()) {
        return false;
    }
    auto &st = ::eka2l1::libretro::state();
    auto *pkgs = st.symsys->get_packages();
    if (!pkgs) return false;
    auto *obj = pkgs->package(static_cast<::eka2l1::manager::uid>(uid), index);
    if (!obj) return false;
    return pkgs->uninstall_package(*obj);
}

// ---- Installation --------------------------------------------------------

LIBRETRO_EKA2L1_API bool retro_eka2l1_rom_needs_rpkg(const char *rom_path) {
    if (!rom_path) return false;
    return ::eka2l1::loader::should_install_requires_additional_rpkg(rom_path);
}

LIBRETRO_EKA2L1_API enum retro_eka2l1_install_error
retro_eka2l1_install_rom(const char *rom_path, const char *rpkg_path) {
    ::eka2l1::libretro::extension_engine_guard guard(
        ::eka2l1::libretro::ENGINE_NEED_STAGE_ONE);
    if (!guard.ok()) {
        return RETRO_EKA2L1_INSTALL_NOT_INITIALISED;
    }
    auto &st = ::eka2l1::libretro::state();
    auto *mngr = st.symsys->get_device_manager();
    if (!mngr) return RETRO_EKA2L1_INSTALL_NOT_INITIALISED;

    const std::string &storage = st.config->storage;
    const std::string root_c   = ::eka2l1::add_path(storage, "drives/c/");
    const std::string root_e   = ::eka2l1::add_path(storage, "drives/e/");
    const std::string root_z   = ::eka2l1::add_path(storage, "drives/z/");
    const std::string rom_resident = ::eka2l1::add_path(storage, "roms/");
    ::eka2l1::common::create_directories(rom_resident);

    ::eka2l1::device_installation_error err = ::eka2l1::device_installation_general_failure;

    if (rpkg_path && rpkg_path[0]) {
        // RPKG-only install OR ROM-needs-RPKG path. Mirror the Android flow:
        // when the ROM itself flagged `should_install_requires_additional_rpkg`,
        // we install the RPKG first and then drop the ROM under the firmware
        // resident dir as SYM.ROM.
        std::string firmware_code;
        err = ::eka2l1::loader::install_rpkg(mngr, rpkg_path, root_z,
                                             firmware_code, nullptr, nullptr);
        if (err == ::eka2l1::device_installation_none && rom_path && rom_path[0]) {
            const std::string rom_dir = ::eka2l1::add_path(storage,
                ::eka2l1::add_path("roms", firmware_code + "\\"));
            ::eka2l1::common::create_directories(rom_dir);
            ::eka2l1::common::copy_file(rom_path,
                ::eka2l1::add_path(rom_dir, "SYM.ROM"), true);
        }
    } else if (rom_path && rom_path[0]) {
        // Self-contained ROM (vpl / fpsx / single-file image).
        err = ::eka2l1::install_firmware(mngr, rom_path, root_c, root_e, root_z,
            rom_resident,
            /*choose=*/[](const std::vector<std::string> &) { return 0; },
            /*progress=*/nullptr, /*cancel=*/nullptr);
    } else {
        return RETRO_EKA2L1_INSTALL_NOT_EXIST;
    }

    if (err == ::eka2l1::device_installation_none) {
        mngr->save_devices();
    }
    return map_dev_err(err);
}

LIBRETRO_EKA2L1_API enum retro_eka2l1_install_error
retro_eka2l1_install_app(const char *sis_path) {
    if (!sis_path || !sis_path[0]) return RETRO_EKA2L1_INSTALL_NOT_EXIST;

    ::eka2l1::libretro::extension_engine_guard guard(
        ::eka2l1::libretro::ENGINE_NEED_STAGE_TWO);
    if (!guard.ok()) {
        return RETRO_EKA2L1_INSTALL_NOT_INITIALISED;
    }
    auto &st = ::eka2l1::libretro::state();

    ::drive_number drv = ::drive_e;
    if (st.symsys->is_s80_device_active()) drv = ::drive_d;

    const std::u16string upath = ::eka2l1::common::utf8_to_ucs2(sis_path);
    const auto rc = static_cast<::eka2l1::package::installation_result>(
        st.symsys->install_package(upath, drv));

    switch (rc) {
        case ::eka2l1::package::installation_result_success: return RETRO_EKA2L1_INSTALL_OK;
        case ::eka2l1::package::installation_result_aborted: return RETRO_EKA2L1_INSTALL_ABORTED;
        case ::eka2l1::package::installation_result_invalid: return RETRO_EKA2L1_INSTALL_INVALID_PACKAGE;
    }
    return RETRO_EKA2L1_INSTALL_UNKNOWN;
}

LIBRETRO_EKA2L1_API enum retro_eka2l1_install_error
retro_eka2l1_install_ngage_game(const char *folder_path) {
    if (!folder_path || !folder_path[0]) return RETRO_EKA2L1_INSTALL_NOT_EXIST;

    ::eka2l1::libretro::extension_engine_guard guard(
        ::eka2l1::libretro::ENGINE_NEED_STAGE_TWO);
    if (!guard.ok()) {
        return RETRO_EKA2L1_INSTALL_NOT_INITIALISED;
    }
    auto &st = ::eka2l1::libretro::state();

    const auto rc = st.symsys->install_ngage_game_card(folder_path,
        /*name_cb=*/nullptr, /*progress_cb=*/nullptr);
    return (rc == ::eka2l1::ngage_game_card_install_success)
        ? RETRO_EKA2L1_INSTALL_OK
        : RETRO_EKA2L1_INSTALL_GENERAL_FAILURE;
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
        if (!pr) return;
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr] app process exited: name=\"%s\" uid=0x%08X type=%d reason=%d category=\"%s\"\n",
            pr->name().c_str(), pr->get_uid(), static_cast<int>(pr->get_exit_type()),
            pr->get_exit_reason(), ::eka2l1::common::ucs2_to_utf8(pr->get_exit_category()).c_str());
    });
    if (kern) kern->unlock();

    // App is running — keep the engine up for retro_run; do not tear down the
    // extension bootstrap session underneath a launched process.
    if (ok) {
        st.extension_session_owned = false;
        st.extension_session_refs = 0;
    }
    return ok;
}

} // extern "C"
