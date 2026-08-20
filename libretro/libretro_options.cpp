// SPDX-License-Identifier: GPL-3.0-or-later
#include "libretro_options.h"
#include "libretro_core_options.h"
#include "libretro_internal.h"

#include <config/config.h>
#include <kernel/kernel.h>
#include <services/window/window.h>
#include <system/epoc.h>

#include <cstdlib>
#include <cstring>

namespace eka2l1::libretro {

option_values &options() {
    static option_values v;
    return v;
}

void set_core_options() {
    if (!env_cb) return;

    unsigned version = 0;
    env_cb(RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION, &version);

    if (version >= 2) {
        env_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2, &options_us);
        return;
    }

    // For very old frontends (RetroArch < 1.7.9 etc.) we'd ideally translate
    // to v0 here; for the iOS target we always require a recent RetroArch
    // build so we don't bother with the long fallback chain.
}

namespace {

const char *get_str_option(const char *key, const char *fallback) {
    if (!env_cb) return fallback;
    retro_variable var = {key, nullptr};
    if (env_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
        return var.value;
    }
    return fallback;
}

eka2l1::config::screen_buffer_sync_option sync_option_from_int(const int v) {
    switch (v) {
        case 1:
            return eka2l1::config::screen_buffer_sync_option_off;
        case 2:
            return eka2l1::config::screen_buffer_sync_option_on;
        default:
            return eka2l1::config::screen_buffer_sync_option_preferred;
    }
}

} // namespace

void apply_options_to_runtime(core_state &st) {
    const auto &o = options();

    if (st.config) {
        st.config->nearest_neighbor_filtering = o.nearest_neighbour;
        st.config->device = static_cast<std::uint32_t>(o.device_index);
        // Kernel idle_event.wait() when no guest thread is runnable.
        st.config->cpu_load_save = true;

        const auto sync_opt = sync_option_from_int(o.screen_buffer_sync);
        st.config->screen_buffer_sync = sync_opt;
        st.config->screen_buffer_sync_string =
            eka2l1::config::get_string_from_screen_buffer_sync_option(sync_opt);
    }

    if (!st.symsys) {
        return;
    }

    auto *kern = st.symsys->get_kernel_system();
    if (!kern) {
        return;
    }

    auto *winserv = reinterpret_cast<window_server *>(kern->get_by_name<service::server>(
        get_winserv_name_by_epocver(kern->get_epoc_version())));
    if (winserv && st.config) {
        winserv->set_screen_sync_buffer_option(
            static_cast<int>(st.config->screen_buffer_sync));
    }
}

void update_options_from_frontend() {
    auto &o = options();

    const char *cpu_be = get_str_option("eka2l1_cpu_backend", "dyncom");
    o.cpu_backend = std::strcmp(cpu_be, "dynarmic") == 0 ? 1 : 0;

    const char *idx = get_str_option("eka2l1_device_index", "0");
    o.device_index = std::atoi(idx);

    const char *nn = get_str_option("eka2l1_nearest_neighbour", "enabled");
    o.nearest_neighbour = std::strcmp(nn, "enabled") == 0;

    const char *sync = get_str_option("eka2l1_screen_buffer_sync", "preferred");
    if (std::strcmp(sync, "off") == 0) {
        o.screen_buffer_sync = 1;
    } else if (std::strcmp(sync, "on") == 0) {
        o.screen_buffer_sync = 2;
    } else {
        o.screen_buffer_sync = 0;
    }

    const char *scale = get_str_option("eka2l1_scale_type", "fit_width");
    if (std::strcmp(scale, "native") == 0)        o.scale_type = 0;
    else if (std::strcmp(scale, "stretch") == 0)  o.scale_type = 2;
    else                                          o.scale_type = 1;

    const char *ratio = get_str_option("eka2l1_scale_ratio", "100");
    o.scale_ratio = std::atoi(ratio);

    const char *gravity = get_str_option("eka2l1_gravity", "center");
    if (std::strcmp(gravity, "left")   == 0) o.gravity = 0;
    else if (std::strcmp(gravity, "top")    == 0) o.gravity = 1;
    else if (std::strcmp(gravity, "right")  == 0) o.gravity = 3;
    else if (std::strcmp(gravity, "bottom") == 0) o.gravity = 4;
    else                                           o.gravity = 2;

    apply_options_to_runtime(state());
}

} // namespace eka2l1::libretro
