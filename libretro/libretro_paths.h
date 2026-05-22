// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>

namespace eka2l1::libretro {

// Resolve the engine *data* root (devices.yml, drives/, j2me/, roms/, …).
//
// - save_dir: emulator working directory (Android `getEmulatorDir()`, e.g.
//   `…/Documents/EKA2L1`) **or** the data root itself (`…/EKA2L1/data`).
// - system_dir: fallback when save_dir is empty (RetroArch "system" dir).
//
// When save_dir is the emulator root, appends `data/` to match standalone
// EKA2L1 (`config.storage` default is the relative path `"data"`).
std::string resolve_storage_dir(const std::string &system_dir,
                                 const std::string &save_dir);

// Parent of the data root when it ends with `/data` (emulator root for cwd).
std::string resolve_emulator_root(const std::string &storage_dir);

// Path of this dynamic library on disk; used to find bundled resources that
// live next to the dylib inside the iOS framework.
std::string get_module_dir();

// Create `data/drives/*` and seed `compat/`, `patch/`, `resources/` under
// emulator root (Android layout), not inside `data/`.
void bootstrap_storage(const std::string &emu_root, const std::string &data_dir);

} // namespace eka2l1::libretro
