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
        "Which installed device firmware to boot. Use the standalone build to "
        "install firmwares first; this option just picks among them by index.",
        NULL,
        "system",
        {
            {"0", "Device #0"},
            {"1", "Device #1"},
            {"2", "Device #2"},
            {"3", "Device #3"},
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
