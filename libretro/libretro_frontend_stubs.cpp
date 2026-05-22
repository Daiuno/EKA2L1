// SPDX-License-Identifier: GPL-3.0-or-later
//
// Stubs for symbols that are normally implemented by the Qt / Android /
// platform-native standalone frontends. The libretro core is a headless
// front-end so we provide minimal no-op replacements; once we add a custom
// libretro-extension for input view callbacks these can be wired up to
// `retro_environment_t` instead.

#include <common/applauncher.h>
#include <drivers/ui/input_dialog.h>

#include "libretro_internal.h"

namespace eka2l1::common {

bool launch_browser(const std::string &url) {
    // RetroArch has no concept of a host browser; just log and pretend success
    // so the EKA2L1 service code doesn't treat it as a fatal error.
    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] launch_browser ignored: %s\n", url.c_str());
    return false;
}

} // namespace eka2l1::common


namespace eka2l1::drivers::ui {

bool open_input_view(const std::u16string & /*initial_text*/, const int /*max_len*/,
                     input_dialog_complete_callback complete_callback) {
    // Fire the callback synchronously with an empty string so any waiting
    // Symbian thread unblocks instead of hanging forever.
    if (complete_callback) {
        complete_callback(std::u16string());
    }
    return false;
}

void close_input_view() {}

void show_yes_no_dialog(const std::u16string & /*text*/,
                        const std::u16string & /*button1_text*/,
                        const std::u16string & /*button2_text*/,
                        yes_no_dialog_complete_callback complete_callback) {
    // Default "no" so blocking notifier sessions resume.
    if (complete_callback) {
        complete_callback(1);
    }
}

} // namespace eka2l1::drivers::ui
