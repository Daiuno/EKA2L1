/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * EKA2L1 libretro core — Symbian-specific extension API.
 *
 * Plain-C header consumed by a custom RetroArch frontend (or any libretro
 * frontend that knows about this core). All symbols are exported with the
 * "retro_eka2l1_" prefix so they NEVER collide with vanilla libretro.h —
 * `libretro.h` itself is shipped untouched from the upstream
 *   https://github.com/Daiuno/libretro-common.git (master)
 * submodule.
 *
 * Lifecycle / automatic engine bootstrap:
 *   Most `retro_eka2l1_*` helpers need a running EKA2L1 engine (kernel +
 *   AppList server, package manager, …). You do NOT have to call
 *   `retro_load_game` first to query apps:
 *
 *   - Before each extension call the core checks whether the engine is up.
 *   - If not, it performs a lightweight boot (stage one, and stage two when
 *     needed). Management calls skip OS/audio threads (no GL required).
 *   - The management session stays up across consecutive `retro_eka2l1_*`
 *     calls so the frontend can `dlopen` once and reuse it. Tear it down with
 *     `retro_eka2l1_shutdown_engine()`, `retro_deinit()`, or `retro_load_game`
 *     (which resets before a real game session). Guest RAM is not kept after
 *     `retro_unload_game`.
 *
 *   Prerequisites (pick one):
 *     1. `retro_set_environment` + `retro_init`  (fills save/system dirs), or
 *     2. `retro_eka2l1_set_storage_paths(system_dir, save_dir)` when you only
 *        `dlopen` the core for a settings screen.
 *
 *   Typical flow:
 *     retro_init();
 *     retro_eka2l1_get_games(0, RETRO_EKA2L1_APP_KIND_USER, &n);
 *     retro_load_game("uid:0x12345678");   // or uid://0x12345678
 *
 *   3. `retro_load_game(path)` either:
 *        - takes a regular `.sis|.sisx|.n-gage|.nge|.app` path → install +
 *          autorun the entry app (`.n-gage` = N-Gage 2.0 service package on
 *          EKA2 / S60v3+ firmware), OR
 *        - takes a synthetic path:
 *            `uid:0x10208BAB`        → run an already-installed app by UID.
 *            `pkg:/abs/path.sis`     → install + run.
 *            `ngage:/abs/folder`     → install an original N-Gage (1.0 / S60v1)
 *                                      game-card dump folder (system/apps/…) +
 *                                      autorun.
 *
 * Threading: all helpers run on the libretro thread (i.e. the thread that
 * called `retro_run` last). Do not call them from a different thread.
 *
 * Memory ownership: every list helper returns POD arrays owned by the core.
 * Pointers stay valid until the next call to the SAME helper, or until
 * `retro_deinit`. Frontend MUST copy out strings it wants to keep.
 *
 * Error model: most helpers return `bool` (`true` on success). Detailed
 * status codes are exposed as `retro_eka2l1_*_error` enums.
 */

#ifndef LIBRETRO_EKA2L1_H
#define LIBRETRO_EKA2L1_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef LIBRETRO_EKA2L1_API
#  if defined(_WIN32) && !defined(__GNUC__)
#    define LIBRETRO_EKA2L1_API __declspec(dllexport)
#  else
#    define LIBRETRO_EKA2L1_API __attribute__((visibility("default")))
#  endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 * Versioning
 * ===========================================================================
 * Bump every time the ABI changes. A frontend should call
 * `retro_eka2l1_extension_version()` and bail out if it doesn't recognise the
 * returned integer.
 */
#define RETRO_EKA2L1_EXTENSION_VERSION 15

LIBRETRO_EKA2L1_API unsigned retro_eka2l1_extension_version(void);

/* ===========================================================================
 * Storage layout
 * ===========================================================================
 * Layout matches standalone EKA2L1 (Android working directory + `data/`):
 *
 *   <emulator_dir>/          e.g. `…/Documents/EKA2L1`  (config.yml, compat/, resources/)
 *     data/                  engine storage (`cfg.storage`, same as Android)
 *       devices.yml
 *       drives/{c,d,e,z}/    firmware Z: under drives/z/
 *       roms/<fw_code>/SYM.ROM
 *       j2me/applist.db      created on first J2ME use if missing
 *
 * `retro_eka2l1_set_storage_paths(system_dir, save_dir)`:
 *   - save_dir  — **emulator working directory** (same as Android
 *                 `Emulator.getEmulatorDir()`, e.g. `…/Documents/EKA2L1`).
 *                 The core resolves `save_dir/data/` as the engine storage
 *                 root. You may also pass `…/EKA2L1/data` directly.
 *   - system_dir — RetroArch "system" directory; used only when save_dir is
 *                  NULL/empty (shared assets, core databases).
 *
 * `retro_eka2l1_get_storage_dir()` returns the resolved `…/data/` root.
 */
LIBRETRO_EKA2L1_API void retro_eka2l1_set_storage_paths(const char *system_dir,
                                                        const char *save_dir);

LIBRETRO_EKA2L1_API const char *retro_eka2l1_get_storage_dir(void);

/* ===========================================================================
 * Devices (installed Symbian firmwares)
 * ===========================================================================
 * Mirrors `eka2l1::device` / `device_manager`. A "device" is a single
 * installed firmware (= what Android's Device List shows). The user must
 * have at least one device installed before any game can boot.
 *
 * The `epoc_version` field is the raw `eka2l1::epocver` enum value, useful
 * for the frontend to filter compatible games (e.g. S60v1 vs S60v5 etc.).
 *
 * `symbian_os_major` / `symbian_os_minor` — Symbian OS release (e.g. 6.0, 7.0,
 * 9.3, 9.4). Derived from `epoc_version`; 0 means unknown for that component.
 *
 * `symbian_platform` — human-readable UI platform name (e.g. "S60v1",
 * "S60v3 FP2", "S^3", "Belle"). UTF-8, owned by the core until the next call
 * to the same device-list helper.
 */
typedef struct retro_eka2l1_device_entry {
    uint32_t index;          /* position inside device_manager */
    uint32_t epoc_version;   /* eka2l1::epocver as raw integer */
    uint32_t machine_uid;    /* Symbian machine UID */
    const char *firmware_code; /* e.g. "RM-356", "RM-237" */
    const char *manufacturer;  /* e.g. "Nokia" */
    const char *model;         /* human-readable model name */
    uint8_t symbian_os_major;  /* e.g. 6, 7, 9, 10 */
    uint8_t symbian_os_minor;  /* e.g. 0, 3, 4, 5 */
    const char *symbian_platform; /* e.g. "S60v3 FP2", "S^3" */
    /* Primary screen mode 1 from firmware wsini.ini (SCR_WIDTH1/SCR_HEIGHT1).
     * Falls back to 176x208 (or 640x200 on S80) when wsini is missing. */
    uint32_t screen_width;
    uint32_t screen_height;
} retro_eka2l1_device_entry;

/* Fills `*out_count` with the number of devices and returns a pointer to an
 * array of `retro_eka2l1_device_entry`. Returns NULL and *out_count = 0 if
 * the engine has not yet been initialised or there are no devices.
 */
LIBRETRO_EKA2L1_API const retro_eka2l1_device_entry *
retro_eka2l1_get_devices(uint32_t *out_count);

LIBRETRO_EKA2L1_API uint32_t retro_eka2l1_get_current_device(void);

/* Returns true if the index is in range and the switch succeeded.
 * `permanent = true` writes the choice back to disk (config.yml).
 */
LIBRETRO_EKA2L1_API bool retro_eka2l1_set_current_device(uint32_t index, bool permanent);

/* Re-walks `<storage>/drives/z/` to pick up new devices (e.g. just installed
 * via `retro_eka2l1_install_rom_ex`).
 */
LIBRETRO_EKA2L1_API void retro_eka2l1_rescan_devices(void);

/* Uninstalls the firmware identified by `firmware_code` (e.g. "RM-356").
 * Matching is case-insensitive. Deletes `<storage>/drives/z/{code}/` and
 * `<storage>/roms/{code}/`, then removes the entry from `devices.yml`.
 *
 * Returns false if the engine is not initialised, `retro_load_game` is active,
 * the firmware is not installed, or a filesystem delete failed.
 *
 * Does not remove shared `drives/c/` or `drives/e/` content written by VPL
 * installs; uninstall user games with `retro_eka2l1_uninstall_package` first.
 */
LIBRETRO_EKA2L1_API bool retro_eka2l1_uninstall_rom(const char *firmware_code);

/* ===========================================================================
 * Apps (launchable applications from the AppList server)
 * ===========================================================================
 * `drive_letter` is the lowercase drive letter on which the app is
 * resident (c/d/e/z/...). `is_system_app == true` for `Z:` apps below the
 * 0x10300000 UID watermark — handy for hiding firmware shells.
 *
 * `app_path` is the Symbian executable path (e.g. `e:\\system\\apps\\foo\\foo.app`).
 *
 * `icon_file` / `icon_file_size` — PNG image bytes (RGBA, premultiplied-free PNG)
 * decoded from the app's Symbian icon (.mbm / .mif / embedded bitmap). Pass directly
 * to `+[UIImage imageWithData:]` on iOS. NULL / 0 when no icon or decode failed.
 * Memory is owned by the core until the next list helper call.
 *
 * `compatible_device` — firmware on which this app has a launchable AppList entry
 * (`app_path` non-NULL). Populated by `retro_eka2l1_install_game` on success and
 * by `retro_eka2l1_get_games` for `RETRO_EKA2L1_APP_KIND_USER` (equals the queried
 * `device_index`). String fields are owned by the core until the next call to the
 * same helper.
 */
typedef struct retro_eka2l1_app_entry {
    uint32_t uid;
    const char *short_caption; /* UTF-8, may be empty */
    const char *long_caption;  /* UTF-8 */
    const char *app_path;      /* UTF-8 Symbian path to .app/.exe */
    void       *icon_file;     /* PNG bytes (see above) */
    size_t      icon_file_size;
    char drive_letter;
    bool is_system_app;
    bool is_hidden;            /* `caps.is_hidden`, surfaced for completeness */
    bool is_user_installed;    /* true when backed by a removable package entry */
    retro_eka2l1_device_entry compatible_device;
} retro_eka2l1_app_entry;

typedef struct retro_eka2l1_install_game_package {
    uint32_t uid;
    int32_t index;
    const char *package_name;
    const char *vendor_name;
} retro_eka2l1_install_game_package;

/* ===========================================================================
 * Games (AppList + optional user package metadata)
 * ===========================================================================
 * App kinds (bitmask — combine with `|`):
 *
 *   RETRO_EKA2L1_APP_KIND_SYSTEM   — Z: ROM shell entries with UID < 0x10300000
 *   RETRO_EKA2L1_APP_KIND_FIRMWARE — AppList apps shipped with firmware (no user
 *                                    removable package registered for the UID)
 *   RETRO_EKA2L1_APP_KIND_USER     — user-installed games that are launchable on
 *                                    `device_index` AND backed by at least one
 *                                    removable package (.sis / .n-gage). Requires
 *                                    a non-NULL `app_path` and a bound package
 *                                    entry (package UID may differ from app UID on
 *                                    S60v1/v2). Use for game libraries and uninstall
 *                                    lists.
 *
 * Pass `0` or `RETRO_EKA2L1_APP_KIND_USER` alone for user-installed launchable
 * games on the chosen firmware. Use `RETRO_EKA2L1_APP_KIND_ALL` for every kind.
 *
 * Each returned entry is keyed by AppList UID (launch UID). When a UID matches
 * multiple requested kinds (e.g. user + firmware), user package metadata wins and
 * `is_user_installed` is true.
 *
 * For `RETRO_EKA2L1_APP_KIND_USER`, `packages` lists removable registry entries
 * bound to the app (by matching UID or install path). `app.uid` is always the
 * AppList launch UID; `packages[].uid` is the package-manager UID used for
 * uninstall.
 *
 * `is_system_app` / `is_user_installed` on `app` reflect the AppList entry;
 * user-installed entries always have `is_user_installed == true`.
 */
enum retro_eka2l1_app_kind {
    RETRO_EKA2L1_APP_KIND_SYSTEM   = 1u << 0,
    RETRO_EKA2L1_APP_KIND_FIRMWARE = 1u << 1,
    RETRO_EKA2L1_APP_KIND_USER     = 1u << 2,
    RETRO_EKA2L1_APP_KIND_ALL      = 0xFFFFFFFFu,
};

typedef struct retro_eka2l1_game_entry {
    retro_eka2l1_app_entry app;
    const retro_eka2l1_install_game_package *packages;
    uint32_t package_count;
} retro_eka2l1_game_entry;

LIBRETRO_EKA2L1_API const retro_eka2l1_game_entry *
retro_eka2l1_get_games(uint32_t device_index, uint32_t app_kinds, uint32_t *out_count);

LIBRETRO_EKA2L1_API bool retro_eka2l1_uninstall_package(uint32_t uid, int32_t index);

/* ===========================================================================
 * Installation primitives
 * ===========================================================================
 * These map 1:1 onto `system/installation/{rpkg,firmware}.h` +
 * `package::manager::install_package` / `system::install_ngage_game_card`.
 *
 * Error codes mirror `device_installation_error` and
 * `package::installation_result` so a frontend that knows the engine can
 * pretty-print specific failures.
 */
enum retro_eka2l1_install_error {
    RETRO_EKA2L1_INSTALL_OK                       = 0,
    RETRO_EKA2L1_INSTALL_NOT_EXIST                = 1,
    RETRO_EKA2L1_INSTALL_INSUFFICIENT             = 2,
    RETRO_EKA2L1_INSTALL_RPKG_CORRUPT             = 3,
    RETRO_EKA2L1_INSTALL_DETERMINE_PRODUCT_FAIL   = 4,
    RETRO_EKA2L1_INSTALL_ALREADY_EXIST            = 5,
    RETRO_EKA2L1_INSTALL_GENERAL_FAILURE          = 6,
    RETRO_EKA2L1_INSTALL_ROM_FAIL_TO_COPY         = 7,
    RETRO_EKA2L1_INSTALL_VPL_FILE_INVALID         = 8,
    RETRO_EKA2L1_INSTALL_ROFS_CORRUPT             = 9,
    RETRO_EKA2L1_INSTALL_ROM_FILE_CORRUPT         = 10,
    RETRO_EKA2L1_INSTALL_FPSX_CORRUPT             = 11,
    RETRO_EKA2L1_INSTALL_ABORTED                  = 50,
    RETRO_EKA2L1_INSTALL_INVALID_PACKAGE          = 51,
    RETRO_EKA2L1_INSTALL_UNSUPPORTED_FIRMWARE     = 52,
    RETRO_EKA2L1_INSTALL_NOT_INITIALISED          = 90,
    RETRO_EKA2L1_INSTALL_UNKNOWN                  = 99
};

/* Returns true if the ROM image at `rom_path` is one of the formats that
 * cannot be installed standalone (S60 v3+ that needs an external RPKG dump).
 *
 * Concretely this wraps `eka2l1::loader::should_install_requires_additional_rpkg`.
 */
LIBRETRO_EKA2L1_API bool retro_eka2l1_rom_needs_rpkg(const char *rom_path);

/* String / PNG pointers in the install out-structs are owned by the core until
 * the next call to the SAME helper (or `retro_deinit`). Copy anything you keep.
 */
typedef struct retro_eka2l1_install_device_result {
    enum retro_eka2l1_install_error error;
    retro_eka2l1_device_entry device; /* meaningful when error == OK */
} retro_eka2l1_install_device_result;

typedef struct retro_eka2l1_install_game_result {
    enum retro_eka2l1_install_error error;
    retro_eka2l1_app_entry app; /* meaningful when error == OK */
    const retro_eka2l1_install_game_package *packages;
    uint32_t package_count;
} retro_eka2l1_install_game_result;

/* Installs a Symbian firmware. Semantics follow the Android launcher:
 *
 *   - `.vpl` package (S60v1/v2/v5, Belle): pass the `.vpl` path as `rom_path`,
 *     leave `rpkg_path = NULL` → uses `install_firmware`.
 *   - Self-contained `SYM.ROM` (S60v1/v2, `retro_eka2l1_rom_needs_rpkg` false):
 *     pass the ROM as `rom_path`, leave `rpkg_path = NULL` → uses `install_rom`.
 *   - Raw `SYM.ROM` dump (S60v3 FP1/FP2): when `retro_eka2l1_rom_needs_rpkg`
 *     returns true, also pass an RPKG via `rpkg_path`.
 *   - `rom_path = NULL`, `rpkg_path` set: install RPKG only.
 *
 * On success fills `out->device`. `out` may be NULL (error code only). */
LIBRETRO_EKA2L1_API enum retro_eka2l1_install_error
retro_eka2l1_install_rom_ex(const char *rom_path, const char *rpkg_path,
                           retro_eka2l1_install_device_result *out);

/* Auto-detect install target:
 *   - directory → original N-Gage (1.0 / S60v1) game-card dump folder whose
 *     root contains `system/apps/<GameName>/<GameName>.aif` (wraps
 *     `system::install_ngage_game_card`; same as EKA2L1 Android "Install
 *     N-Gage game" / desktop "Install N-Gage card game"). Requires EKA1
 *     firmware (e.g. NEM-4 N-Gage, RH-29 QD).
 *   - .sis / .sisx / .n-gage / .nge / .app file → Symbian install package via
 *     `install_package` (.sis on E:, S80 on D:). `.n-gage` / `.nge` are the
 *     N-Gage 2.0 service distribution format (S60v3+ with N-Gage client).
 * On success fills `out->app` (and `out->packages` for `.sis` installs).
 *   - SIS / package path: newly-added removable packages plus AppList metadata;
 *     polls firmware profiles until one exposes a launchable `app_path`.
 *   - N-Gage card folder: copies to virtual E: then reads the mounted game's
 *     `.aif` / AppList entry (`out->packages` stays empty — no SIS package).
 * If no firmware can launch a SIS game, returns
 * `RETRO_EKA2L1_INSTALL_UNSUPPORTED_FIRMWARE` and rolls back the install.
 * `out` may be NULL (error code only). */
LIBRETRO_EKA2L1_API enum retro_eka2l1_install_error
retro_eka2l1_install_game(const char *path, retro_eka2l1_install_game_result *out);

/* ===========================================================================
 * App-launch helpers
 * ===========================================================================
 * `retro_load_game` already accepts these synthetic paths (see comment at
 * top of file), but exposing the operations directly lets a frontend implement
 * one-tap launch from its own UI without crafting a path. Both calls must be
 * issued AFTER `retro_load_game` has succeeded once (i.e. the GL context is
 * up and stage_two boot is done). They return `false` if the engine isn't
 * ready or if the UID is not present in the AppList.
 */
LIBRETRO_EKA2L1_API bool retro_eka2l1_launch_app(uint32_t uid);

/* ===========================================================================
 * Text / question dialogs (Symbian HUI + Notifier)
 * ===========================================================================
 * Mirrors `eka2l1::drivers::ui::input_dialog.h` and the Android
 * `Emulator.showInputDialog` / `showQuestionDialog` flow.
 *
 * Threading:
 *   - Request callbacks fire on the libretro thread (inside `retro_run`).
 *   - Frontend MUST dispatch UI to the main thread, then call the submit
 *     helpers when the user acts (from any thread — the core is thread-safe).
 *   - Do NOT call submit helpers synchronously inside the request callback
 *     unless you intentionally want an immediate cancel (empty / no).
 *
 * Input dialog:
 *   - `max_length >= 0` — show a text field prefilled with `initial_text`.
 *   - `max_length < 0`  — Symbian closed the dialog programmatically
 *     (`ehui_close_input_view`); dismiss any visible UI without submitting.
 *   - `retro_eka2l1_submit_input(text)` — user confirmed; pass NULL or "" to
 *     cancel / close (matches Android `submitInput("")`).
 *
 * Question dialog (Notifier — independent from the text input dialog above):
 *   - Triggered via `retro_eka2l1_question_dialog_callback_t` with display
 *     labels in `button_yes` / `button_no` (UTF-8). These are UI labels only;
 *     they are NOT passed to `retro_eka2l1_submit_question_response`.
 *   - Empty `button_yes` → platform default "OK"; empty `button_no` → "Cancel".
 *   - `retro_eka2l1_submit_question_response(value)` — single integer result:
 *       1 — user tapped the positive button (`button_yes` / OK).
 *       0 — user tapped the negative button (`button_no` / Cancel).
 *     There is no programmatic-dismiss callback for question dialogs (unlike
 *     text input's `max_length < 0`). Dismiss your UI after calling submit.
 *   - Does NOT call or affect `close_input_view` / text-input state.
 */
typedef struct retro_eka2l1_input_dialog_request {
    const char *initial_text; /* UTF-8, may be "" */
    int         max_length;   /* Symbian limit; < 0 = programmatic close */
} retro_eka2l1_input_dialog_request;

typedef struct retro_eka2l1_question_dialog_request {
    const char *text;        /* UTF-8, lines joined with '\n' */
    const char *button_yes;  /* empty → platform default "OK" */
    const char *button_no;   /* empty → platform default "Cancel" */
} retro_eka2l1_question_dialog_request;

typedef void (*retro_eka2l1_input_dialog_callback_t)(
    const retro_eka2l1_input_dialog_request *request);
typedef void (*retro_eka2l1_question_dialog_callback_t)(
    const retro_eka2l1_question_dialog_request *request);

LIBRETRO_EKA2L1_API void retro_eka2l1_set_input_dialog_callback(
    retro_eka2l1_input_dialog_callback_t callback);
LIBRETRO_EKA2L1_API void retro_eka2l1_set_question_dialog_callback(
    retro_eka2l1_question_dialog_callback_t callback);

LIBRETRO_EKA2L1_API void retro_eka2l1_submit_input(const char *text_utf8);

/* `value`: 0 = negative button (`button_no`), 1 = positive (`button_yes`). */
LIBRETRO_EKA2L1_API void retro_eka2l1_submit_question_response(int value);

/* ===========================================================================
 * Misc helpers
 * ===========================================================================
 * `retro_eka2l1_get_engine_version()` returns a static "x.y.z-git" string
 * for the underlying EKA2L1 engine. Useful for "About" screens.
 */
LIBRETRO_EKA2L1_API const char *retro_eka2l1_get_engine_version(void);

/* Drops a management-only engine session (no OS/audio threads). No-op while
 * `retro_load_game` owns the session — use `retro_unload_game` / `retro_deinit`
 * in that case. Frontends that cache the dylib should call this before loading
 * a different core, so guest ROM/heap from the firmware UI are released.
 */
LIBRETRO_EKA2L1_API void retro_eka2l1_shutdown_engine(void);

#ifdef __cplusplus
}
#endif

#endif /* LIBRETRO_EKA2L1_H */
