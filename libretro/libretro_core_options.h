// SPDX-License-Identifier: GPL-3.0-or-later
//
// EKA2L1 libretro core option definitions (core-options v2 format).
//
// Each entry follows the same shape as the upstream cores under
// libretro-super/dist/info/. Defaults are picked to maximize compatibility
// on iOS without JIT: `cpu_backend = dyncom`, `nearest_neighbour = true`.

#pragma once

#include <libretro.h>

#ifdef __cplusplus
extern "C" {
#endif

static struct retro_core_option_v2_category option_cats_us[] = {
    {"system", "System", "Symbian device emulation."},
    {"video",  "Video",  "Display & scaling."},
    {NULL, NULL, NULL},
};

#define EKA2L1_DEVICE_OPTION_ENTRY(n) { #n, "Device #" #n },

#define EKA2L1_DEVICE_OPTION_ENTRIES \
    EKA2L1_DEVICE_OPTION_ENTRY(0)  EKA2L1_DEVICE_OPTION_ENTRY(1)  \
    EKA2L1_DEVICE_OPTION_ENTRY(2)  EKA2L1_DEVICE_OPTION_ENTRY(3)  \
    EKA2L1_DEVICE_OPTION_ENTRY(4)  EKA2L1_DEVICE_OPTION_ENTRY(5)  \
    EKA2L1_DEVICE_OPTION_ENTRY(6)  EKA2L1_DEVICE_OPTION_ENTRY(7)  \
    EKA2L1_DEVICE_OPTION_ENTRY(8)  EKA2L1_DEVICE_OPTION_ENTRY(9)  \
    EKA2L1_DEVICE_OPTION_ENTRY(10) EKA2L1_DEVICE_OPTION_ENTRY(11) \
    EKA2L1_DEVICE_OPTION_ENTRY(12) EKA2L1_DEVICE_OPTION_ENTRY(13) \
    EKA2L1_DEVICE_OPTION_ENTRY(14) EKA2L1_DEVICE_OPTION_ENTRY(15) \
    EKA2L1_DEVICE_OPTION_ENTRY(16) EKA2L1_DEVICE_OPTION_ENTRY(17) \
    EKA2L1_DEVICE_OPTION_ENTRY(18) EKA2L1_DEVICE_OPTION_ENTRY(19) \
    EKA2L1_DEVICE_OPTION_ENTRY(20) EKA2L1_DEVICE_OPTION_ENTRY(21) \
    EKA2L1_DEVICE_OPTION_ENTRY(22) EKA2L1_DEVICE_OPTION_ENTRY(23) \
    EKA2L1_DEVICE_OPTION_ENTRY(24) EKA2L1_DEVICE_OPTION_ENTRY(25) \
    EKA2L1_DEVICE_OPTION_ENTRY(26) EKA2L1_DEVICE_OPTION_ENTRY(27) \
    EKA2L1_DEVICE_OPTION_ENTRY(28) EKA2L1_DEVICE_OPTION_ENTRY(29) \
    EKA2L1_DEVICE_OPTION_ENTRY(30) EKA2L1_DEVICE_OPTION_ENTRY(31) \
    EKA2L1_DEVICE_OPTION_ENTRY(32) EKA2L1_DEVICE_OPTION_ENTRY(33) \
    EKA2L1_DEVICE_OPTION_ENTRY(34) EKA2L1_DEVICE_OPTION_ENTRY(35) \
    EKA2L1_DEVICE_OPTION_ENTRY(36) EKA2L1_DEVICE_OPTION_ENTRY(37) \
    EKA2L1_DEVICE_OPTION_ENTRY(38) EKA2L1_DEVICE_OPTION_ENTRY(39) \
    EKA2L1_DEVICE_OPTION_ENTRY(40) EKA2L1_DEVICE_OPTION_ENTRY(41) \
    EKA2L1_DEVICE_OPTION_ENTRY(42) EKA2L1_DEVICE_OPTION_ENTRY(43) \
    EKA2L1_DEVICE_OPTION_ENTRY(44) EKA2L1_DEVICE_OPTION_ENTRY(45) \
    EKA2L1_DEVICE_OPTION_ENTRY(46) EKA2L1_DEVICE_OPTION_ENTRY(47) \
    EKA2L1_DEVICE_OPTION_ENTRY(48) EKA2L1_DEVICE_OPTION_ENTRY(49)

static struct retro_core_option_v2_definition option_defs_us[] = {
    {
        "eka2l1_cpu_backend",
        "CPU Backend",
        "CPU Backend",
        "Choose between the IR cache interpreter (works everywhere) and the "
        "Dynarmic ARM JIT (fast, requires JIT-capable iOS like 26+ with "
        "StikDebug).",
        NULL,
        "system",
        {
            {"dyncom",   "IR Interpreter (Compatible)"},
            {"dynarmic", "Dynarmic JIT (Fast, JIT required)"},
            {NULL, NULL},
        },
        "dyncom",
    },
    {
        "eka2l1_device_index",
        "Symbian Device",
        "Symbian Device",
        "Which installed device firmware to boot (index 0–49). Install "
        "firmwares first via the standalone build or retro_eka2l1_install_rom_ex.",
        NULL,
        "system",
        {
            EKA2L1_DEVICE_OPTION_ENTRIES
            {NULL, NULL},
        },
        "0",
    },
    {
        "eka2l1_screen_buffer_sync",
        "Screen Buffer Sync",
        "Screen Buffer Sync",
        "After each WServ redraw, read the GPU framebuffer back into the CPU "
        "screen chunk. 'Preferred' enables this on EKA1 (Symbian 6/7) devices "
        "only; 'Off' is recommended for libretro performance on EKA2.",
        NULL,
        "video",
        {
            {"preferred", "Preferred (EKA1 only)"},
            {"off",       "Off (recommended)"},
            {"on",        "On (always)"},
            {NULL, NULL},
        },
        "preferred",
    },
    {
        "eka2l1_nearest_neighbour",
        "Nearest-Neighbour Filter",
        "Nearest-Neighbour Filter",
        "Disable bilinear filtering — gives a crisp pixel-accurate image, at "
        "the cost of slight shimmer when scaling.",
        NULL,
        "video",
        {
            {"enabled",  "Enabled"},
            {"disabled", "Disabled"},
            {NULL, NULL},
        },
        "enabled",
    },
    {
        "eka2l1_scale_type",
        "Scale Type",
        "Scale Type",
        "How to fit the Symbian screen into the libretro framebuffer.",
        NULL,
        "video",
        {
            {"native",    "Native (no scaling)"},
            {"fit_width", "Fit to width"},
            {"stretch",   "Stretch to fill"},
            {NULL, NULL},
        },
        "fit_width",
    },
    {
        "eka2l1_scale_ratio",
        "Scale Ratio (%)",
        "Scale Ratio (%)",
        "Multiplier applied on top of `Scale Type`.",
        NULL,
        "video",
        {
            { "50", "50%"}, { "75", "75%"}, {"100", "100%"},
            {"125","125%"}, {"150","150%"}, {"200", "200%"},
            {NULL, NULL},
        },
        "100",
    },
    {
        "eka2l1_gravity",
        "Gravity",
        "Gravity",
        "Where the scaled screen sits inside the framebuffer.",
        NULL,
        "video",
        {
            {"left",   "Left"},
            {"top",    "Top"},
            {"center", "Centre"},
            {"right",  "Right"},
            {"bottom", "Bottom"},
            {NULL, NULL},
        },
        "center",
    },
    {NULL, NULL, NULL, NULL, NULL, NULL, {{0}}, NULL},
};

static struct retro_core_options_v2 options_us = {
    option_cats_us,
    option_defs_us,
};

#ifdef __cplusplus
}
#endif
