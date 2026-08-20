// SPDX-License-Identifier: GPL-3.0-or-later
#include "libretro_internal.h"
#include "libretro_paths.h"

#include <common/log.h>

#if defined(ENABLE_SCRIPTING)

#include <dlfcn.h>
#include <unistd.h>

#include <cstdlib>
#include <string>

namespace eka2l1::libretro {

namespace {
void *g_ffi_lib_handle = nullptr;
}

void prepare_scripting_ffi() {
    if (g_ffi_lib_handle) {
        return;
    }

    std::string libpath;
    const std::string dir = get_module_dir();
    if (!dir.empty()) {
        const std::string candidate = dir + "/eka2l1.libretro";
        if (access(candidate.c_str(), F_OK) == 0) {
            libpath = candidate;
        }
    }

    if (libpath.empty()) {
        Dl_info info{};
        if (dladdr(reinterpret_cast<void *>(&prepare_scripting_ffi), &info) && info.dli_fname) {
            libpath = info.dli_fname;
        }
    }

    if (libpath.empty()) {
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr] Lua FFI: unable to resolve core dylib path\n");
        return;
    }

    void *handle = dlopen(libpath.c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (!handle) {
        handle = dlopen(libpath.c_str(), RTLD_NOW | RTLD_GLOBAL | RTLD_NOLOAD);
    }
    if (!handle) {
        EKA2L1_LR_LOG(RETRO_LOG_ERROR, "[eka2l1-lr] Lua FFI: dlopen(RTLD_GLOBAL) failed: %s\n",
            dlerror() ? dlerror() : "unknown");
        return;
    }

    g_ffi_lib_handle = handle;
    setenv("EKA2L1_FFI_LIBRARY", libpath.c_str(), 1);
    EKA2L1_LR_LOG(RETRO_LOG_WARN,
        "[eka2l1-lr] Lua FFI host library: %s\n", libpath.c_str());
}

void release_scripting_ffi() {
    if (!g_ffi_lib_handle) {
        return;
    }
    dlclose(g_ffi_lib_handle);
    g_ffi_lib_handle = nullptr;
}

} // namespace eka2l1::libretro

#else

namespace eka2l1::libretro {

void prepare_scripting_ffi() {}
void release_scripting_ffi() {}

} // namespace eka2l1::libretro

#endif
