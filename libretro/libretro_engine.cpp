// SPDX-License-Identifier: GPL-3.0-or-later
#include "libretro_engine.h"
#include "libretro_host.h"
#include "libretro_audio.h"
#include "libretro_emu_window.h"
#include "libretro_input.h"
#include "libretro_internal.h"
#include "libretro_options.h"
#include "libretro_paths.h"
#include "libretro_screen.h"

#include <common/cvt.h>
#include <common/fileutils.h>
#include <common/log.h>
#include <common/path.h>
#include <common/platform.h>
#include <config/app_settings.h>
#include <config/config.h>
#include <drivers/graphics/graphics.h>
#include <drivers/sensor/sensor.h> // complete type for unique_ptr::~unique_ptr
#include <kernel/codeseg.h>
#include <kernel/ipc.h>
#include <kernel/kernel.h>
#include <kernel/process.h>
#include <kernel/thread.h>
#include <package/manager.h>
#include <services/applist/applist.h>
#include <system/devices.h>
#include <system/epoc.h>
#include <utils/apacmd.h>
#include <vfs/vfs.h>

#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <chrono>
#include <sys/stat.h>

extern "C" void eka2l1_lr_log_chunk_adjust(const char *process_name,
    const std::uint32_t process_uid, const std::int32_t handle,
    const std::int32_t type, const std::int32_t a1, const std::int32_t a2,
    const std::int32_t result, const std::uint32_t bottom_before,
    const std::uint32_t top_before, const std::uint32_t bottom_after,
    const std::uint32_t top_after, const std::uint32_t committed_after,
    const std::uint32_t max_size) {
    if (process_uid != 0x10009D8F && result == 0) {
        return;
    }

    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] chunk_adjust: process=\"%s\" uid=0x%08X h=0x%X "
        "type=%d a1=0x%X a2=0x%X result=%d bottom=0x%X->0x%X "
        "top=0x%X->0x%X committed=0x%X max=0x%X\n",
        process_name ? process_name : "none", process_uid, handle, type, a1, a2,
        result, bottom_before, bottom_after, top_before, top_after,
        committed_after, max_size);
}

namespace eka2l1::libretro {

namespace {

eka2l1::config::state &cfg_singleton() {
    static eka2l1::config::state cfg;
    return cfg;
}

std::string hex32(const std::uint32_t value) {
    char buf[11];
    std::snprintf(buf, sizeof(buf), "0x%08X", value);
    return buf;
}

std::string describe_guest_pc(kernel_system *kern, kernel::process *process,
    const std::uint32_t pc) {
    if (!kern || !process || pc == 0) {
        return "none";
    }

    for (const auto &obj : kern->get_codeseg_list()) {
        auto *seg = reinterpret_cast<kernel::codeseg *>(obj.get());
        if (!seg) {
            continue;
        }

        const auto base = seg->get_code_run_addr(process);
        const auto size = seg->get_code_size();
        if (base <= pc && pc < base + size) {
            return common::ucs2_to_utf8(seg->get_full_path()) +
                "+" + hex32(pc - base);
        }
    }

    return "unmapped";
}

void set_luajit_runtime_mode(const bool enable_jit) {
#if defined(_WIN32)
    _putenv_s("EKA2L1_LUAJIT_ENABLE_JIT", enable_jit ? "1" : "0");
#else
    setenv("EKA2L1_LUAJIT_ENABLE_JIT", enable_jit ? "1" : "0", 1);
#endif
}

void forward_core_log_to_frontend(const int level, const char *msg) {
    if (log_cb) {
        log_cb(static_cast<retro_log_level>(level), "%s", msg);
    } else {
        std::fputs(msg, stderr);
    }
}

} // namespace

eka2l1::config::state &extension_config_storage() {
    return cfg_singleton();
}

void reset_extension_config_storage() {
    auto &cfg = cfg_singleton();
    cfg.~state();
    new (&cfg) eka2l1::config::state{};
}

namespace {

std::atomic<std::uint64_t> g_teardown_cooldown_until_ns{0};

constexpr std::uint64_t kTeardownCooldownNs = 1'000'000'000ULL;

std::uint64_t monotonic_ns() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

} // namespace

bool engine_reload_in_cooldown() {
    const std::uint64_t until =
        g_teardown_cooldown_until_ns.load(std::memory_order_acquire);
    if (until == 0) {
        return false;
    }

    return monotonic_ns() < until;
}

void mark_engine_teardown_cooldown() {
    g_teardown_cooldown_until_ns.store(monotonic_ns() + kTeardownCooldownNs,
        std::memory_order_release);
    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] engine reload blocked for 1s after teardown\n");
}

void engine_clear_teardown_cooldown() {
    g_teardown_cooldown_until_ns.store(0, std::memory_order_release);
}

// Complete kernel startup after a management bootstrap that had no firmware yet.
// install_rom_ex / get_devices keep symsys without startup(); get_games needs kern_.
bool engine_finish_stage_one_startup(core_state &st) {
    if (!st.symsys || !st.config) {
        return false;
    }
    if (st.stage_one_started && st.symsys->get_dispatcher()) {
        return true;
    }

    eka2l1::device_manager *dvc = st.symsys->get_device_manager();
    if (!dvc || dvc->total() == 0) {
        return false;
    }

    if (!st.stage_one_started) {
        st.symsys->startup();
        st.stage_one_started = true;
        st.symsys->add_system_reset_callback([&st](eka2l1::system *the_sys) {
            if (st.gl_ready && st.graphics_driver) {
                register_screen_present_callbacks(the_sys);
            }
        });
    }

    auto &cfg = *st.config;
    if (cfg.device >= dvc->total()) {
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr] device index %u out of range, using 0\n", cfg.device);
        cfg.device = 0;
    }
    // reset() selects the profile before loading its ROM and creating the dispatcher.
    if (!st.symsys->set_device(cfg.device)) {
        EKA2L1_LR_LOG(RETRO_LOG_ERROR,
            "[eka2l1-lr] failed to load firmware for device %u\n", cfg.device);
        return false;
    }

    const std::string data_root = cfg.storage;
    st.symsys->mount(::drive_c, ::drive_media::physical,
        eka2l1::add_path(data_root, "drives/c/"), ::io_attrib_internal);
    st.symsys->mount(::drive_d, ::drive_media::physical,
        eka2l1::add_path(data_root, "drives/d/"), ::io_attrib_internal);
    st.symsys->mount(::drive_e, ::drive_media::physical,
        eka2l1::add_path(data_root, "drives/e/"), ::io_attrib_removeable);
    return true;
}

bool engine_stage_one(core_state &st, const bool allow_empty_devices) {
    if (engine_reload_in_cooldown()) {
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr] engine_stage_one blocked — teardown cooldown active\n");
        return false;
    }

    eka2l1::log::setup_log(nullptr);
    eka2l1::log::attach_libretro_log_sink(forward_core_log_to_frontend,
                                          st.system_dir.empty()
                                              ? nullptr
                                              : st.system_dir.c_str());

    const std::string data_root = resolve_storage_dir(st.system_dir, st.save_dir);
    const std::string emu_root = resolve_emulator_root(data_root);
    bootstrap_storage(emu_root, data_root);

    // Match Android: cwd = <EKA2L1>/ (config.yml, resources/, compat/), storage = data/.
    if (!emu_root.empty()) {
        eka2l1::common::set_current_directory(emu_root);
    }

    auto &cfg = cfg_singleton();
    cfg.storage = data_root;
    cfg.deserialize();
    cfg.storage = data_root;

    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] paths: emu_root=%s data=%s\n",
        emu_root.c_str(), data_root.c_str());
    if (!st.system_dir.empty()) {
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] core log file: %s/EKA2L1.log (spdlog + libretro log)\n",
            st.system_dir.c_str());
    }

    bool jit_capable = false;
    const bool can_query_jit = env_cb &&
        env_cb(RETRO_ENVIRONMENT_GET_JIT_CAPABLE, &jit_capable);
    if (env_cb) {
        update_options_from_frontend();
    }
    if (options().cpu_backend == 1 && (!can_query_jit || !jit_capable)) {
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr] Dynarmic requested but frontend did not report JIT support; using dyncom\n");
    }
    // Management APIs (get_devices / install_*) share this bootstrap but never
    // attach StikDebug. Do not honor eka2l1_cpu_backend=dynarmic here.
    const bool use_jit_backend = !allow_empty_devices && options().cpu_backend == 1 &&
        can_query_jit && jit_capable;
    st.jit_cpu_backend = use_jit_backend;
    cfg.cpu_backend = use_jit_backend ? "dynarmic" : "dyncom";
    if (env_cb) {
        cfg.device = options().device_index;
    }
    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] active device index: %u (from %s)\n",
        cfg.device, env_cb ? "core options" : "config.yml");
    st.config = &cfg;
    set_luajit_runtime_mode(use_jit_backend);
    apply_options_to_runtime(st);

#if defined(ENABLE_SCRIPTING)
    prepare_scripting_ffi();
#endif

    st.app_settings = std::make_unique<eka2l1::config::app_settings>(&cfg);

    eka2l1::system_create_components comp;
    comp.audio_    = nullptr;
    comp.graphics_ = nullptr;
    comp.conf_     = &cfg;
    comp.settings_ = st.app_settings.get();

    st.symsys = std::make_unique<eka2l1::system>(comp);
    const ::arm_emulator_type cpu_executor =
#if EKA2L1_ARCH(ARM)
        use_jit_backend ? ::arm_emulator_type::r12l1 : ::arm_emulator_type::dyncom;
#else
        use_jit_backend ? ::arm_emulator_type::dynarmic : ::arm_emulator_type::dyncom;
#endif
    st.symsys->set_cpu_executor_type(cpu_executor);
    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] CPU backend: config=%s executor=%d jit_capable=%d queried=%d luajit_jit=%d\n",
        cfg.cpu_backend.c_str(), static_cast<int>(cpu_executor),
        jit_capable ? 1 : 0, can_query_jit ? 1 : 0,
        use_jit_backend ? 1 : 0);

    eka2l1::device_manager *dvc = st.symsys->get_device_manager();
    if (!dvc || dvc->total() == 0) {
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr] no Symbian device under %s — install firmware first\n",
            data_root.c_str());
        if (!allow_empty_devices) {
            st.app_settings.reset();
            st.symsys.reset();
            st.config = nullptr;
            st.stage_one_started = false;
            return false;
        }
        // Extension callers (install_rom_ex, get_devices on empty storage) only
        // need config + device_manager; skip kernel startup until firmware exists.
        return true;
    }

    // Keep firmware management available so a broken installation can be repaired.
    return engine_finish_stage_one_startup(st) || allow_empty_devices;
}

namespace {

void register_kernel_debug_callbacks(core_state &st) {
    if (auto *kern = st.symsys->get_kernel_system()) {
        kern->register_thread_kill_callback([](kernel::thread *thread,
            const std::string &category, const std::int32_t reason) {
            auto *process = thread ? thread->owning_process() : nullptr;
            auto *ctx = thread ? &thread->get_thread_context() : nullptr;
            auto *kern_owner = thread ? thread->get_kernel_object_owner() : nullptr;
            const std::uint32_t pc = ctx ? ctx->get_pc() : 0;
            const std::uint32_t lr = ctx ? ctx->get_lr() : 0;
            auto *local_data = thread ? thread->get_local_data() : nullptr;
            EKA2L1_LR_LOG(RETRO_LOG_WARN,
                "[eka2l1-lr] thread killed: thread=\"%s\" process=\"%s\" uid=0x%08X "
                "type=%d reason=%d category=\"%s\" pc=0x%08X(%s) lr=0x%08X(%s) "
                "sp=0x%08X cpsr=0x%08X r0=0x%08X r1=0x%08X r2=0x%08X r3=0x%08X "
                "trap=0x%08X leave_depth=%d last_svc=0x%X\n",
                thread ? thread->name().c_str() : "none",
                process ? process->name().c_str() : "none",
                process ? process->get_uid() : 0,
                thread ? static_cast<int>(thread->get_exit_type()) : -1,
                reason, category.c_str(),
                pc, describe_guest_pc(kern_owner, process, pc).c_str(),
                lr, describe_guest_pc(kern_owner, process, lr).c_str(),
                ctx ? ctx->get_sp() : 0,
                ctx ? ctx->cpsr : 0,
                ctx ? ctx->cpu_registers[0] : 0,
                ctx ? ctx->cpu_registers[1] : 0,
                ctx ? ctx->cpu_registers[2] : 0,
                ctx ? ctx->cpu_registers[3] : 0,
                local_data ? local_data->trap_handler.ptr_address() : 0,
                thread ? thread->get_leave_depth() : 0,
                thread ? thread->last_syscall() : 0);
            notify_guest_thread_killed(thread, category, reason);
        });
        kern->register_ipc_send_callback([](const std::string &server_name, const int ord,
            const ipc_arg &args, const address reqsts_addr, kernel::thread *sender) {
            static std::uint64_t cdl_ipc_serial = 0;
            if (server_name != "CdlServer" && server_name != "cdlserver") {
                return;
            }

            ++cdl_ipc_serial;
            if (cdl_ipc_serial <= 32 || (cdl_ipc_serial % 256) == 0) {
                auto *process = sender ? sender->owning_process() : nullptr;
                EKA2L1_LR_LOG(RETRO_LOG_INFO,
                    "[eka2l1-lr] CdlServer IPC #%llu: opcode=0x%X sender=\"%s\" "
                    "process=\"%s\" uid=0x%08X reqsts=0x%08X args=[0x%X,0x%X,0x%X,0x%X] flag=0x%X\n",
                    static_cast<unsigned long long>(cdl_ipc_serial), ord,
                    sender ? sender->name().c_str() : "none",
                    process ? process->name().c_str() : "none",
                    process ? process->get_uid() : 0,
                    static_cast<std::uint32_t>(reqsts_addr),
                    args.args[0], args.args[1], args.args[2], args.args[3], args.flag);
            }
        });
    }
}

// Replace firmware FEP DLLs with host-bridged patches (same as Android/Qt
// stage-two init). avkonfep_general.dll routes text input through
// EHUIOpenGlobalTextView → ehui_open_input_view → retro_eka2l1 input callbacks.
void install_host_bridge_fep_patches(eka2l1::system *symsys) {
    if (!symsys) {
        return;
    }

    const epocver symbian_ver = symsys->get_symbian_version_use();
    io_system *io = symsys->get_io_system();
    if (!io) {
        return;
    }

    struct patch_entry {
        const char16_t *firmware_path;
        const char *patch_rel;
        epocver min_ver;
        const char *label;
        bool required_for_text_input;
    };

    static constexpr patch_entry kPatches[] = {
        { u"Z:\\sys\\bin\\avkonfep.dll", "patch/avkonfep_general.dll",
          epocver::epoc93fp1, "avkonfep (host IME → HUI input dialog)", true },
        { u"Z:\\sys\\bin\\goommonitor.dll", "patch/goommonitor_general.dll",
          epocver::epoc94, "goommonitor", false },
    };

    std::string cwd;
    eka2l1::common::get_current_directory(cwd);

    for (const patch_entry &entry : kPatches) {
        if (symbian_ver < entry.min_ver) {
            continue;
        }

        const std::string source = eka2l1::absolute_path(entry.patch_rel, cwd);
        if (!eka2l1::common::exists(source)) {
            if (entry.required_for_text_input) {
                EKA2L1_LR_LOG(RETRO_LOG_WARN,
                    "[eka2l1-lr][input] missing %s at %s — FEP text input will "
                    "NOT reach frontend callbacks. Rebuild core with "
                    "EKA2L1_BUILD_PATCH=ON (Symbian SDK).\n",
                    entry.patch_rel, source.c_str());
            }
            continue;
        }

        const auto dest_opt = io->get_raw_path(entry.firmware_path);
        if (!dest_opt.has_value()) {
            EKA2L1_LR_LOG(RETRO_LOG_WARN,
                "[eka2l1-lr][input] firmware path not found for %s\n",
                entry.label);
            continue;
        }

        const std::string dest = eka2l1::common::ucs2_to_utf8(dest_opt.value());
        const std::string backup = dest + ".bak";
        if (eka2l1::common::exists(dest) && !eka2l1::common::exists(backup)) {
            eka2l1::common::move_file(dest, backup);
        }

        if (!eka2l1::common::copy_file(source, dest, true)) {
            EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                "[eka2l1-lr][input] failed to install %s → %s\n",
                source.c_str(), dest.c_str());
            continue;
        }

        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr][input] installed %s → %s\n",
            entry.label, dest.c_str());
    }
}

bool engine_mount_z_and_packages(core_state &st) {
    const std::string storage = st.config->storage;
    st.symsys->mount(::drive_z, ::drive_media::rom,
        eka2l1::add_path(storage, "drives/z/"),
        ::io_attrib_internal | ::io_attrib_write_protected);

    install_host_bridge_fep_patches(st.symsys.get());
    st.symsys->initialize_user_parties();

    if (auto *pkg = st.symsys->get_packages()) {
        pkg->load_registries();
        pkg->migrate_legacy_registries();
    }

    return true;
}

bool engine_start_runtime_threads(core_state &st) {
    if (st.audio_driver && !st.stage_two_extension_only && os_thread_is_running()) {
        return true;
    }

    if (st.audio_driver) {
        if (st.symsys) {
            st.symsys->set_audio_driver(nullptr);
        }
        st.audio_driver.reset();
        st.sensor_driver.reset();
    }

    st.audio_driver = std::make_unique<libretro_audio_driver>(
        static_cast<std::uint32_t>(st.config->audio_master_volume),
        st.config->midi_backend == eka2l1::config::MIDI_BACKEND_MINIBAE
            ? eka2l1::drivers::player_type_minibae
            : eka2l1::drivers::player_type_tsf);
    st.audio_driver->set_bank_path(eka2l1::drivers::MIDI_BANK_TYPE_HSB, st.config->hsb_bank_path);
    st.audio_driver->set_bank_path(eka2l1::drivers::MIDI_BANK_TYPE_SF2, st.config->sf2_bank_path);
    st.audio_driver->resume();
    st.symsys->set_audio_driver(st.audio_driver.get());

    {
        struct stat sf2_st{};
        const std::string &sf2 = st.config->sf2_bank_path;
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] MIDI bank sf2=%s exists=%d midi_backend=%s\n",
            sf2.c_str(),
            (stat(sf2.c_str(), &sf2_st) == 0) ? 1 : 0,
            st.config->midi_backend_string.c_str());
    }

    st.sensor_driver = eka2l1::drivers::sensor_driver::instantiate();
    if (st.sensor_driver) {
        st.symsys->set_sensor_driver(st.sensor_driver.get());
    }

    register_kernel_debug_callbacks(st);

    if (st.graphics_driver) {
        register_screen_present_callbacks(st.symsys.get());
    }

    setup_input_bridge(st);
    st.stage_two_extension_only = false;
    start_os_thread();
    return true;
}

} // namespace

bool engine_stage_two(core_state &st, const bool extension_only) {
    if (!st.symsys) {
        return false;
    }

    if (!engine_finish_stage_one_startup(st)) {
        EKA2L1_LR_LOG(RETRO_LOG_ERROR,
            "[eka2l1-lr] stage two: kernel not started (install firmware first)\n");
        return false;
    }

    if (st.stage_two_done) {
        if (!extension_only && st.stage_two_extension_only) {
            apply_options_to_runtime(st);
            return engine_start_runtime_threads(st);
        }
        if (!extension_only && !os_thread_is_running()) {
            EKA2L1_LR_LOG(RETRO_LOG_WARN,
                "[eka2l1-lr] stage two complete but OS thread absent — "
                "restarting runtime workers\n");
            return engine_start_runtime_threads(st);
        }
        return true;
    }

    eka2l1::device_manager *dvc = st.symsys->get_device_manager();
    if (!dvc || !dvc->get_current()) {
        EKA2L1_LR_LOG(RETRO_LOG_ERROR,
            "[eka2l1-lr] stage two: no current device\n");
        return false;
    }

    if (!engine_mount_z_and_packages(st)) {
        return false;
    }

    apply_options_to_runtime(st);
    st.stage_two_done = true;

    if (extension_only) {
        st.stage_two_extension_only = true;
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] stage two (extension-only): no OS/audio threads\n");
        return true;
    }

    st.stage_two_extension_only = false;
    return engine_start_runtime_threads(st);
}

void engine_request_exit_if_started(core_state &st) {
    if (st.symsys && st.stage_one_started) {
        st.symsys->prepare_reschedule();
        st.symsys->request_exit();
    }
}

void engine_drop_runtime_workers(core_state &st) {
    if (st.symsys) {
        st.symsys->set_audio_driver(nullptr);
        st.symsys->set_sensor_driver(nullptr);
    }
    st.audio_driver.reset();
    st.sensor_driver.reset();
    st.stage_two_done = false;
    st.stage_two_extension_only = false;
    st.guest_app_running.store(false, std::memory_order_release);
    st.guest_app_uid = 0;
    st.guest_shutdown_scheduled.store(false, std::memory_order_release);
    st.pending_environment_shutdown.store(false, std::memory_order_release);
}

void engine_reset_stale_session_for_reload(core_state &st) {
    engine_drop_runtime_workers(st);

    if (!st.symsys && !st.stage_one_started) {
        return;
    }

    EKA2L1_LR_LOG(RETRO_LOG_WARN,
        "[eka2l1-lr] tearing down stale engine session before reload "
        "(retro_unload_game was skipped)\n");

    engine_prepare_shutdown_threads(st);

    const std::string system_dir = st.system_dir;
    const std::string save_dir   = st.save_dir;

    if (st.graphics_driver) {
        if (st.gl_ready) {
            release_hw_graphics_resources(st, false);
        } else {
            st.graphics_driver->abort();
        }
    }

    st.window.reset();
    if (st.symsys) {
        st.symsys->set_audio_driver(nullptr);
    }
    st.app_settings.reset();
    st.symsys.reset();
    st.config = nullptr;
    st.graphics_driver.reset();
    reset_libretro_screen_session_state(st);

    st.stage_one_started = false;
    st.game_loaded       = false;
    st.gl_ready          = false;
    st.first_frame       = true;
    st.jit_cpu_backend   = false;

    st.system_dir = system_dir;
    st.save_dir   = save_dir;
}

namespace {

bool is_abnormal_guest_exit(const kernel::process *pr) {
    if (!pr) {
        return false;
    }

    using kernel::entity_exit_type;
    const auto type = pr->get_exit_type();
    if (type == entity_exit_type::panic) {
        return true;
    }

    if (type == entity_exit_type::kill) {
        const std::string category = common::ucs2_to_utf8(pr->get_exit_category());
        return category.empty() || category == "None";
    }

    return false;
}

bool is_abnormal_thread_kill(kernel::thread *thread) {
    if (!thread) {
        return false;
    }

    using kernel::entity_exit_type;
    const auto type = thread->get_exit_type();
    return type == entity_exit_type::panic || type == entity_exit_type::kill;
}

bool guest_process_matches(const core_state &st, kernel::process *pr) {
    if (!pr || !st.guest_app_running.load(std::memory_order_acquire)) {
        return false;
    }

    return st.guest_app_uid != 0 && pr->get_uid() == st.guest_app_uid;
}

void schedule_guest_app_shutdown(const char *trigger) {
    auto &st = state();
    bool expected = false;
    if (!st.guest_shutdown_scheduled.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel)) {
        return;
    }

    st.guest_app_running.store(false, std::memory_order_release);

    st.crash_at_load_generation =
        st.load_generation.load(std::memory_order_acquire);
    signal_os_thread_shutdown_async();

    st.pending_environment_shutdown.store(true, std::memory_order_release);

    EKA2L1_LR_LOG(RETRO_LOG_WARN,
        "[eka2l1-lr] guest app fatal (%s) — scheduling guest crash handling\n",
        trigger ? trigger : "unknown");

    if (eka2l1::libretro::log_cb) {
        eka2l1::libretro::log_cb(RETRO_LOG_ERROR, "[EKA2L1] Symbian App Killed schedule_guest_app_shutdown");
    }
}

void force_immediate_worker_teardown(core_state &st) {
    EKA2L1_LR_LOG(RETRO_LOG_WARN,
        "[eka2l1-lr] guest crash: force-releasing OS/audio workers on main thread\n");

    engine_request_exit_if_started(st);
    if (st.gl_ready) {
        release_hw_graphics_resources(st, true);
        reset_libretro_screen_session_state(st);
    } else {
        if (st.symsys) {
            st.symsys->abandon_graphics_resources();
        }
        prepare_graphics_shutdown_for_os_join(st);
    }
    // Join workers after abort; detach only if join times out (last resort).
    stop_os_thread();
    force_detach_libretro_audio_thread();
    engine_drop_runtime_workers(st);
}

} // namespace

void mark_guest_app_launched(const std::uint32_t uid) {
    auto &st = state();
    st.guest_app_uid = uid;
    st.guest_app_running.store(true, std::memory_order_release);
    st.guest_shutdown_scheduled.store(false, std::memory_order_release);
    st.pending_environment_shutdown.store(false, std::memory_order_release);
    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] guest app session started uid=0x%08X\n", uid);
}

void notify_guest_app_process_exit(kernel::process *pr) {
    if (!pr) {
        return;
    }

    EKA2L1_LR_LOG(RETRO_LOG_WARN,
        "[eka2l1-lr] app process exited: name=\"%s\" uid=0x%08X type=%d reason=%d category=\"%s\"\n",
        pr->name().c_str(), pr->get_uid(), static_cast<int>(pr->get_exit_type()),
        pr->get_exit_reason(), common::ucs2_to_utf8(pr->get_exit_category()).c_str());

    auto &st = state();
    if (!guest_process_matches(st, pr)) {
        return;
    }

    if (!is_abnormal_guest_exit(pr)) {
        st.guest_app_running.store(false, std::memory_order_release);
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] guest app exited normally — Symbian shell stays up\n");
        return;
    }

    schedule_guest_app_shutdown("process exit");
}

void notify_guest_thread_killed(kernel::thread *thread, const std::string &category,
    const std::int32_t reason) {
    (void)category;
    (void)reason;

    if (!thread || !is_abnormal_thread_kill(thread)) {
        if (eka2l1::libretro::log_cb) {
            eka2l1::libretro::log_cb(RETRO_LOG_ERROR, "[EKA2L1] Symbian App Killed !is_abnormal_thread_kill");
        }
        return;
    }

    if (!guest_process_matches(state(), thread->owning_process())) {
        return;
    }

    schedule_guest_app_shutdown("thread kill");
}

bool poll_pending_environment_shutdown() {
    auto &st = state();
    if (!st.pending_environment_shutdown.load(std::memory_order_acquire)) {
        return false;
    }

    st.pending_environment_shutdown.store(false, std::memory_order_release);

    if (st.load_generation.load(std::memory_order_acquire)
        != st.crash_at_load_generation) {
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr] discarding stale guest-crash teardown — "
            "a newer retro_load_game already started\n");
        return false;
    }

    force_immediate_worker_teardown(st);

    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] retro_run: guest crash handled\n");

    return true;
}

void engine_prepare_shutdown_threads(core_state &st) {
    unregister_screen_present_callbacks();
    engine_request_exit_if_started(st);
    if (os_thread_is_running()) {
        stop_os_thread();
    }
}

void engine_shutdown_game_session(core_state &st) {
    engine_prepare_shutdown_threads(st);

    if (st.graphics_driver) {
        if (st.gl_ready) {
            release_hw_graphics_resources(st, false);
        } else {
            st.graphics_driver->abort();
        }
    }

    st.window.reset();
    st.sensor_driver.reset();

    // symsys owns dsp_epoc_player → player_tsf objects that still reference
    // libretro_audio_driver via player_tsf::driver_. Tear the engine down
    // before resetting st.audio_driver so player destructors can detach safely.
    if (st.symsys) {
        st.symsys->set_audio_driver(nullptr);

        // Frontend context_destroy may have already run; abandon again if needed so
        // ~system_impl does not replay GLES/VG destructors against a dead GL context.
        if (!st.gl_ready) {
            st.symsys->abandon_graphics_resources();
        }
    }

    st.app_settings.reset();
    st.symsys.reset();
    st.config = nullptr;

    st.audio_driver.reset();
    st.graphics_driver.reset();
    reset_libretro_screen_session_state(st);

    shutdown_libretro_audio_globals();
    reset_os_thread_state();
    reset_extension_config_storage();
    release_scripting_ffi();
    eka2l1::log::shutdown_log();

    st.system_dir.clear();
    st.save_dir.clear();
    st.content_path.clear();
    st.launch_arg.clear();
    st.launch_action = core_state::pending_action::none;
    st.target_app_uid = 0;
    st.game_loaded = false;
    st.stage_one_started = false;
    st.stage_two_done = false;
    st.stage_two_extension_only = false;
    st.gl_ready = false;
    st.first_frame = true;
    st.jit_cpu_backend = false;
    st.extension_session_owned = false;
    st.extension_session_refs = 0;
    st.guest_app_running.store(false, std::memory_order_release);
    st.guest_app_uid = 0;
    st.pending_environment_shutdown.store(false, std::memory_order_release);
    st.guest_shutdown_scheduled.store(false, std::memory_order_release);
}

void engine_teardown_extension_session(core_state &st) {
    engine_prepare_shutdown_threads(st);
    engine_shutdown_game_session(st);
}

bool extension_ensure_engine(core_state &st, const std::uint32_t need) {
    const bool want_one = (need & ENGINE_NEED_STAGE_ONE) != 0;
    const bool want_two = (need & ENGINE_NEED_STAGE_TWO) != 0;

    if (!want_one && !want_two) {
        return true;
    }

    if (st.save_dir.empty() && st.system_dir.empty()) {
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr] extension engine: no storage — call retro_init() or "
            "retro_eka2l1_set_storage_paths() first\n");
        return false;
    }

    // Engine already up. A prior install_rom / get_devices may have left
    // symsys without startup(); finish that before stage two touches kern_.
    if (st.symsys) {
        if (!st.stage_one_started && (want_two || want_one)) {
            if (!engine_finish_stage_one_startup(st) && want_two) {
                return false;
            }
        }
        if (!want_two || st.stage_two_done) {
            return true;
        }
        // Frontend started stage_one via retro_load_game but GL not ready yet.
        if (st.game_loaded && !st.gl_ready) {
            EKA2L1_LR_LOG(RETRO_LOG_WARN,
                "[eka2l1-lr] extension needs stage two but GL context is not "
                "ready — finish retro_load_game / context_reset first\n");
            return false;
        }
        const bool extension_only = st.extension_session_owned && !st.game_loaded;
        return engine_stage_two(st, extension_only);
    }

    // Cold bootstrap for extension-only callers.
    if (!engine_stage_one(st, /*allow_empty_devices=*/true)) {
        return false;
    }

    st.extension_session_owned = true;
    ++st.extension_session_refs;
    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] management engine session started (persists until shutdown)\n");

    if (want_two && !engine_stage_two(st, /*extension_only=*/true)) {
        engine_teardown_extension_session(st);
        if (st.extension_session_refs > 0) {
            --st.extension_session_refs;
        }
        return false;
    }

    return true;
}

void extension_release_engine(core_state &st) {
    if (st.extension_session_refs > 0) {
        --st.extension_session_refs;
    }

    // A real game session took over — management no longer owns the engine.
    if (st.game_loaded) {
        st.extension_session_owned = false;
        return;
    }

    // Keep the management session across retro_eka2l1_* calls. Tear down via
    // retro_eka2l1_shutdown_engine / retro_deinit / retro_load_game reset.
}

void extension_shutdown_idle_engine() {
    auto &st = state();
    if (st.game_loaded) {
        return;
    }

    if (!st.symsys && !st.stage_one_started && !os_thread_is_running()) {
        return;
    }

    const std::string system_dir = st.system_dir;
    const std::string save_dir = st.save_dir;

    engine_prepare_shutdown_threads(st);
    {
        std::lock_guard<std::mutex> guard(st.lock);
        if (st.game_loaded) {
            return;
        }
        engine_shutdown_game_session(st);
        st.system_dir = system_dir;
        st.save_dir = save_dir;
    }

    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] management engine session shut down\n");
}

namespace {

applist_server *resolve_applist(core_state &st) {
    if (!st.symsys) {
        return nullptr;
    }
    auto *kern = st.symsys->get_kernel_system();
    if (!kern) {
        return nullptr;
    }
    const auto sv_name = get_app_list_server_name_by_epocver(kern->get_epoc_version());
    return reinterpret_cast<applist_server *>(kern->get_by_name<service::server>(sv_name));
}

} // namespace

bool launch_app_in_session(std::uint32_t uid) {
    auto &st = state();
    if (!st.symsys || !st.stage_two_done) {
        EKA2L1_LR_TRACE("launch_app_in_session: engine not ready");
        return false;
    }

    auto *alserv = resolve_applist(st);
    if (!alserv) {
        EKA2L1_LR_TRACE("launch_app_in_session: no applist server");
        return false;
    }

    auto *reg = alserv->get_registration(uid);
    if (!reg) {
        EKA2L1_LR_TRACE("launch_app_in_session: UID 0x%08X not registered", uid);
        return false;
    }

    epoc::apa::command_line cmd;
    cmd.launch_cmd_ = epoc::apa::command_create;

    EKA2L1_LR_TRACE("launch_app_in_session: kern->lock UID=0x%08X", uid);
    auto *kern = st.symsys->get_kernel_system();
    if (kern) {
        kern->lock();
    }

    const bool ok = alserv->launch_app(*reg, cmd, nullptr, notify_guest_app_process_exit);

    if (kern) {
        kern->unlock();
    }
    EKA2L1_LR_TRACE("launch_app_in_session: leave ok=%d", ok ? 1 : 0);

    if (ok) {
        mark_guest_app_launched(uid);
    }

    return ok;
}

} // namespace eka2l1::libretro
