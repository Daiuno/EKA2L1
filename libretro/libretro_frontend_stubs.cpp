// SPDX-License-Identifier: GPL-3.0-or-later
//
// Platform UI hooks normally implemented by the Qt / Android standalone
// frontends. The libretro core forwards Symbian HUI / Notifier dialog
// requests to the host via `retro_eka2l1_*` extension callbacks.

#include <common/applauncher.h>
#include <common/cvt.h>
#include <drivers/ui/input_dialog.h>

#include "libretro_eka2l1.h"
#include "libretro_internal.h"

#include <mutex>
#include <string>
#include <utility>

namespace {

std::mutex g_dialog_mutex;

retro_eka2l1_input_dialog_callback_t g_input_request_cb = nullptr;
retro_eka2l1_question_dialog_callback_t g_question_request_cb = nullptr;

eka2l1::drivers::ui::input_dialog_complete_callback g_input_pending_cb;
eka2l1::drivers::ui::yes_no_dialog_complete_callback g_question_pending_cb;

retro_eka2l1_input_dialog_request g_input_request{};
retro_eka2l1_question_dialog_request g_question_request{};

std::string g_input_initial_text;
std::string g_question_text;
std::string g_question_yes;
std::string g_question_no;

bool g_fep_cursor_fallback_active = false;
eka2l1::drivers::ui::fep_text_injection_callback g_fep_inject_callback;

enum class pending_dialog_submit_kind {
    none,
    input,
    question,
};

pending_dialog_submit_kind g_pending_submit_kind = pending_dialog_submit_kind::none;
std::u16string g_pending_input_text;
int g_pending_question_value = 0;

void complete_input_pending(const std::u16string &result) {
    eka2l1::drivers::ui::input_dialog_complete_callback cb;
    {
        std::lock_guard<std::mutex> lock(g_dialog_mutex);
        if (!g_input_pending_cb) {
            return;
        }
        cb = std::move(g_input_pending_cb);
        g_input_pending_cb = nullptr;
    }
    cb(result);
}

void complete_question_pending(const int value) {
    eka2l1::drivers::ui::yes_no_dialog_complete_callback cb;
    {
        std::lock_guard<std::mutex> lock(g_dialog_mutex);
        if (!g_question_pending_cb) {
            return;
        }
        cb = std::move(g_question_pending_cb);
        g_question_pending_cb = nullptr;
    }
    cb(value);
}

void reset_all_dialog_state() {
    std::lock_guard<std::mutex> lock(g_dialog_mutex);

    if (g_input_pending_cb) {
        auto cb = std::move(g_input_pending_cb);
        g_input_pending_cb = nullptr;
        cb(std::u16string());
    }

    if (g_question_pending_cb) {
        auto cb = std::move(g_question_pending_cb);
        g_question_pending_cb = nullptr;
        cb(0);
    }

    g_input_request_cb = nullptr;
    g_question_request_cb = nullptr;
    g_fep_cursor_fallback_active = false;
    g_fep_inject_callback = nullptr;
    g_pending_submit_kind = pending_dialog_submit_kind::none;
    g_pending_input_text.clear();
}

} // namespace

namespace eka2l1::libretro {

void reset_input_dialog_frontend() {
    reset_all_dialog_state();
}

void flush_pending_dialog_submits() {
    pending_dialog_submit_kind kind = pending_dialog_submit_kind::none;
    std::u16string input_text;
    int question_value = 0;

    {
        std::lock_guard<std::mutex> lock(g_dialog_mutex);
        kind = g_pending_submit_kind;
        g_pending_submit_kind = pending_dialog_submit_kind::none;
        input_text = std::move(g_pending_input_text);
        question_value = g_pending_question_value;
    }

    switch (kind) {
    case pending_dialog_submit_kind::input:
        complete_input_pending(input_text);
        break;
    case pending_dialog_submit_kind::question:
        complete_question_pending(question_value);
        break;
    default:
        break;
    }
}

} // namespace eka2l1::libretro

extern "C" {

LIBRETRO_EKA2L1_API void retro_eka2l1_set_input_dialog_callback(
    retro_eka2l1_input_dialog_callback_t callback) {
    std::lock_guard<std::mutex> lock(g_dialog_mutex);
    g_input_request_cb = callback;
    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr][input] frontend input-dialog callback %s\n",
        callback ? "registered" : "cleared");
}

LIBRETRO_EKA2L1_API void retro_eka2l1_set_question_dialog_callback(
    retro_eka2l1_question_dialog_callback_t callback) {
    std::lock_guard<std::mutex> lock(g_dialog_mutex);
    g_question_request_cb = callback;
    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr][input] frontend question-dialog callback %s\n",
        callback ? "registered" : "cleared");
}

LIBRETRO_EKA2L1_API void retro_eka2l1_submit_input(const char *text_utf8) {
    const std::string text = text_utf8 ? text_utf8 : "";
    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr][input] submit_input queued len=%zu cancelled=%s\n",
        text.size(), text.empty() ? "yes" : "no");
    {
        std::lock_guard<std::mutex> lock(g_dialog_mutex);
        g_pending_submit_kind = pending_dialog_submit_kind::input;
        g_pending_input_text = eka2l1::common::utf8_to_ucs2(text);
    }
}

LIBRETRO_EKA2L1_API void retro_eka2l1_submit_question_response(const int value) {
    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr][input] submit_question_response queued value=%d (%s)\n",
        value, value ? "yes/ok" : "no/cancel");
    {
        std::lock_guard<std::mutex> lock(g_dialog_mutex);
        g_pending_submit_kind = pending_dialog_submit_kind::question;
        g_pending_question_value = value;
    }
}

} // extern "C"

namespace eka2l1::common {

bool launch_browser(const std::string &url) {
    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] launch_browser ignored: %s\n", url.c_str());
    return false;
}

} // namespace eka2l1::common

namespace eka2l1::drivers::ui {

bool open_input_view(const std::u16string &initial_text, const int max_len,
                     input_dialog_complete_callback complete_callback) {
    retro_eka2l1_input_dialog_callback_t request_cb = nullptr;

    if (!complete_callback) {
        return false;
    }

    input_dialog_complete_callback cancel_cb;
    {
        std::lock_guard<std::mutex> lock(g_dialog_mutex);

        if (g_input_pending_cb) {
            EKA2L1_LR_LOG(RETRO_LOG_WARN,
                "[eka2l1-lr][input] open_input_view: rejected — dialog already active\n");
            return false;
        }

        if (!g_input_request_cb) {
            cancel_cb = std::move(complete_callback);
        } else {
            g_input_pending_cb = std::move(complete_callback);
            request_cb = g_input_request_cb;

            g_input_initial_text = common::ucs2_to_utf8(initial_text);
            g_input_request.initial_text = g_input_initial_text.c_str();
            g_input_request.max_length = max_len;
        }
    }

    if (cancel_cb) {
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr][input] open_input_view: no frontend callback registered — "
            "auto-cancel (Symbian HUI path)\n");
        cancel_cb(std::u16string());
        return false;
    }

    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr][input] open_input_view: requesting frontend UI initial_len=%zu max_len=%d\n",
        initial_text.length(), max_len);
    request_cb(&g_input_request);
    return true;
}

void close_input_view() {
    retro_eka2l1_input_dialog_callback_t request_cb = nullptr;

    {
        std::lock_guard<std::mutex> lock(g_dialog_mutex);
        request_cb = g_input_request_cb;
    }

    if (request_cb) {
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr][input] close_input_view: Symbian programmatic dismiss\n");
        retro_eka2l1_input_dialog_request dismiss_request{};
        dismiss_request.initial_text = nullptr;
        dismiss_request.max_length = -1;
        request_cb(&dismiss_request);
    }

    complete_input_pending(std::u16string());
}

void show_yes_no_dialog(const std::u16string &text,
                        const std::u16string &button1_text,
                        const std::u16string &button2_text,
                        yes_no_dialog_complete_callback complete_callback) {
    retro_eka2l1_question_dialog_callback_t request_cb = nullptr;

    if (!complete_callback) {
        return;
    }

    yes_no_dialog_complete_callback cancel_cb;
    {
        std::lock_guard<std::mutex> lock(g_dialog_mutex);

        if (g_question_pending_cb) {
            cancel_cb = std::move(complete_callback);
        } else if (!g_question_request_cb) {
            cancel_cb = std::move(complete_callback);
        } else {
            g_question_pending_cb = std::move(complete_callback);
            request_cb = g_question_request_cb;

            g_question_text = common::ucs2_to_utf8(text);
            g_question_yes = common::ucs2_to_utf8(button1_text);
            g_question_no = common::ucs2_to_utf8(button2_text);
            g_question_request.text = g_question_text.c_str();
            g_question_request.button_yes = g_question_yes.c_str();
            g_question_request.button_no = g_question_no.c_str();
        }
    }

    if (cancel_cb) {
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr][input] show_yes_no_dialog: busy or no frontend callback — auto no\n");
        cancel_cb(0);
        return;
    }

    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr][input] show_yes_no_dialog: requesting frontend UI\n");
    request_cb(&g_question_request);
}

bool try_open_fep_text_cursor_input(const std::u16string &initial_text, const int max_len,
                                    fep_text_injection_callback inject_callback) {
    if (!inject_callback || !g_input_request_cb) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_dialog_mutex);
        if (g_fep_cursor_fallback_active || g_input_pending_cb) {
            return false;
        }
        g_fep_cursor_fallback_active = true;
        g_fep_inject_callback = std::move(inject_callback);
    }

    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr][input] FEP SetTextCursor fallback → requesting frontend UI\n");

    const bool opened = open_input_view(initial_text, max_len,
        [](const std::u16string &result) {
            fep_text_injection_callback inject;
            {
                std::lock_guard<std::mutex> lock(g_dialog_mutex);
                inject = std::move(g_fep_inject_callback);
                g_fep_inject_callback = nullptr;
                g_fep_cursor_fallback_active = false;
            }
            if (inject) {
                inject(result);
            }
        });

    if (!opened) {
        std::lock_guard<std::mutex> lock(g_dialog_mutex);
        g_fep_cursor_fallback_active = false;
        g_fep_inject_callback = nullptr;
    }

    return opened;
}

} // namespace eka2l1::drivers::ui
