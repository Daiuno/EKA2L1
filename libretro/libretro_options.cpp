// SPDX-License-Identifier: GPL-3.0-or-later
#include "libretro_options.h"
#include "libretro_core_options.h"
#include "libretro_internal.h"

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

} // namespace

void update_options_from_frontend() {
    auto &o = options();

    const char *cpu_be = get_str_option("eka2l1_cpu_backend", "dyncom");
    o.cpu_backend = std::strcmp(cpu_be, "dynarmic") == 0 ? 1 : 0;

    const char *idx = get_str_option("eka2l1_device_index", "0");
    o.device_index = std::atoi(idx);

    const char *nn = get_str_option("eka2l1_nearest_neighbour", "enabled");
    o.nearest_neighbour = std::strcmp(nn, "enabled") == 0;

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
}

} // namespace eka2l1::libretro
