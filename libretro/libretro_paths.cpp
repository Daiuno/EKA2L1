// SPDX-License-Identifier: GPL-3.0-or-later
#include "libretro_paths.h"
#include "libretro_internal.h"

#include <common/fileutils.h>
#include <common/path.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <dlfcn.h>
#include <mach-o/dyld.h>
#endif

namespace eka2l1::libretro {

namespace {

std::string ensure_trailing_slash(std::string path) {
    if (path.empty()) {
        return path;
    }
    const char last = path.back();
    if (last != '/' && last != '\\') {
        path.push_back('/');
    }
    return path;
}

bool dir_exists(const std::string &p) {
    struct stat st{};
    if (stat(p.c_str(), &st) != 0) {
        return false;
    }
    return S_ISDIR(st.st_mode);
}

bool dir_is_empty(const std::string &p) {
    DIR *d = opendir(p.c_str());
    if (!d) {
        return true;
    }
    bool empty = true;
    for (;;) {
        struct dirent *e = readdir(d);
        if (!e) {
            break;
        }
        if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) {
            continue;
        }
        empty = false;
        break;
    }
    closedir(d);
    return empty;
}

const char *yesno(const bool value) {
    return value ? "yes" : "no";
}

void copy_file(const std::string &src, const std::string &dst) {
    std::ifstream is(src, std::ios::binary);
    if (!is) {
        return;
    }
    std::ofstream os(dst, std::ios::binary | std::ios::trunc);
    if (!os) {
        return;
    }
    os << is.rdbuf();
}

void copy_tree(const std::string &src, const std::string &dst) {
    DIR *d = opendir(src.c_str());
    if (!d) {
        return;
    }
    eka2l1::common::create_directories(dst);
    for (;;) {
        struct dirent *e = readdir(d);
        if (!e) {
            break;
        }
        if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) {
            continue;
        }
        const std::string child_src = eka2l1::add_path(src, e->d_name);
        const std::string child_dst = eka2l1::add_path(dst, e->d_name);
        struct stat st{};
        if (stat(child_src.c_str(), &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            copy_tree(child_src, child_dst);
        } else if (S_ISREG(st.st_mode)) {
            copy_file(child_src, child_dst);
        }
    }
    closedir(d);
}

} // namespace

std::string resolve_emulator_root(const std::string &storage_dir) {
    if (storage_dir.empty()) {
        return {};
    }
    std::string root = storage_dir;
    while (!root.empty() && (root.back() == '/' || root.back() == '\\')) {
        root.pop_back();
    }
    static const char suffix[] = "/data";
    if (root.size() > sizeof(suffix) - 1 &&
        root.compare(root.size() - (sizeof(suffix) - 1), sizeof(suffix) - 1, suffix) == 0) {
        return ensure_trailing_slash(root.substr(0, root.size() - (sizeof(suffix) - 1)));
    }
    return ensure_trailing_slash(root);
}

std::string resolve_storage_dir(const std::string &system_dir,
                                 const std::string &save_dir) {
    std::string root;
    if (!save_dir.empty()) {
        root = save_dir;
    } else if (!system_dir.empty()) {
        root = system_dir;
    } else {
        return "data/";
    }
    root = ensure_trailing_slash(root);

    const auto path_exists = [](const std::string &p) {
        struct stat st{};
        return stat(p.c_str(), &st) == 0;
    };

    const auto has_firmware_tree = [&](const std::string &base) {
        const std::string z_drive = eka2l1::add_path(base, "drives/z/");
        if (dir_exists(z_drive) && !dir_is_empty(z_drive)) {
            return true;
        }
        return path_exists(eka2l1::add_path(base, "devices.yml"));
    };

    static const char data_suffix[] = "/data";
    const bool root_is_data =
        root.size() > sizeof(data_suffix) - 1 &&
        root.compare(root.size() - (sizeof(data_suffix) - 1), sizeof(data_suffix) - 1,
                     data_suffix) == 0;

    if (root_is_data) {
        return root;
    }

    const std::string data_root = ensure_trailing_slash(eka2l1::add_path(root, "data"));
    if (has_firmware_tree(data_root)) {
        return data_root;
    }
    if (has_firmware_tree(root)) {
        return root;
    }

    return data_root;
}

std::string get_module_dir() {
#if defined(__APPLE__)
    Dl_info info{};
    if (dladdr(reinterpret_cast<const void *>(&get_module_dir), &info) && info.dli_fname) {
        std::string fname(info.dli_fname);
        const auto pos = fname.find_last_of('/');
        if (pos != std::string::npos) {
            return fname.substr(0, pos);
        }
    }
#endif
    return {};
}

void bootstrap_storage(const std::string &emu_root, const std::string &data_dir) {
    const std::string root = ensure_trailing_slash(emu_root);

    if (!data_dir.empty()) {
        for (const char *sub : {"drives/c/", "drives/d/", "drives/e/", "drives/z/", "roms/", "j2me/"}) {
            eka2l1::common::create_directories(eka2l1::add_path(data_dir, sub));
        }
    }

    if (root.empty()) {
        return;
    }

    eka2l1::common::create_directories(eka2l1::add_path(root, "compat/"));
    eka2l1::common::create_directories(eka2l1::add_path(root, "patch/"));
    eka2l1::common::create_directories(eka2l1::add_path(root, "resources/"));
    eka2l1::common::create_directories(eka2l1::add_path(root, "scripts/"));

    const std::string bundle_root = get_module_dir();
    if (bundle_root.empty()) {
        return;
    }

    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] bootstrap resources: bundle_patch=%s bundle_scripts=%s "
        "runtime_patch_empty=%s runtime_scripts_empty=%s\n",
        yesno(dir_exists(eka2l1::add_path(bundle_root, "patch"))),
        yesno(dir_exists(eka2l1::add_path(bundle_root, "scripts"))),
        yesno(dir_is_empty(eka2l1::add_path(root, "patch/"))),
        yesno(dir_is_empty(eka2l1::add_path(root, "scripts/"))));

    struct copy_pair {
        const char *src;
        const char *dst;
    };
    const copy_pair copy_table[] = {
        {"compat", "compat/"},
        {"patch",  "patch/"},
        {"scripts", "scripts/"},
    };

    for (const auto &pair : copy_table) {
        const std::string src = eka2l1::add_path(bundle_root, pair.src);
        const std::string dst = eka2l1::add_path(root, pair.dst);
        if (!dir_exists(src)) {
            continue;
        }
        // Bundled compat scripts must track the core; stale runtime copies
        // (e.g. old common.lua without libretro FFI fixes) break scripting.
        const bool always_refresh = (std::strcmp(pair.src, "scripts") == 0);
        if (!always_refresh && !dir_is_empty(dst)) {
            continue;
        }
        copy_tree(src, dst);
    }

    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] bootstrap resources done: runtime_patch_empty=%s "
        "runtime_scripts_empty=%s\n",
        yesno(dir_is_empty(eka2l1::add_path(root, "patch/"))),
        yesno(dir_is_empty(eka2l1::add_path(root, "scripts/"))));

    // Android copies Assets/gles/* into <emu_root>/resources/ (flat), not data/resources/.
    const std::string res_dst = eka2l1::add_path(root, "resources/");
    const std::string gles_src = eka2l1::add_path(bundle_root, "Assets/gles");
    const std::string sprite_marker = eka2l1::add_path(res_dst, "sprite_norm.frag");
    struct stat sprite_st{};
    const bool need_gles_seed =
        dir_exists(gles_src) && (stat(sprite_marker.c_str(), &sprite_st) != 0);
    if (need_gles_seed) {
        copy_tree(gles_src, res_dst);
    }

    const std::string assets_src = eka2l1::add_path(bundle_root, "Assets");
    if (dir_exists(assets_src)) {
        const std::string upscale_src = eka2l1::add_path(assets_src, "upscale");
        if (dir_exists(upscale_src)) {
            copy_tree(upscale_src, eka2l1::add_path(res_dst, "upscale"));
        }
        for (const char *bank : {"defaultbank.hsb", "defaultbank.sf2"}) {
            const std::string bank_src = eka2l1::add_path(assets_src, bank);
            const std::string bank_dst = eka2l1::add_path(res_dst, bank);
            struct stat st{};
            if (stat(bank_dst.c_str(), &st) != 0 && stat(bank_src.c_str(), &st) == 0) {
                copy_file(bank_src, bank_dst);
            }
        }
    }
}

} // namespace eka2l1::libretro
