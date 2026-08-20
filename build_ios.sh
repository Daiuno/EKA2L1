#!/usr/bin/env bash
# EKA2L1 iOS Libretro Framework Build Script
#
# Produces:
#   build/ios-arm64-libretro/eka2l1.libretro.framework
# containing an ad-hoc signed arm64 dylib with `install_name` rewritten to
# the framework-relative path so RetroArch-iOS can load it directly.
#
# Requirements:
#   - macOS host with the Xcode command-line tools (clang, codesign, install_name_tool)
#   - CMake 3.22+
#   - An iPhoneOS SDK visible to `xcrun --sdk iphoneos --show-sdk-path`
#   - python3 (used by EKA2L1's build system for resource generation)
#   - curl + tar (needed only on the first run, to fetch the FFmpeg source)

set -euo pipefail

BUILD_DIR="build/ios-arm64-libretro"
FRAMEWORK_NAME="eka2l1.libretro.framework"
TARGET_BINARY="eka2l1.libretro"
# libretro-super core-info convention: <corename>_libretro.info. Placed
# alongside the framework so a packaging step can copy framework + info to
# RetroArch's cores/ + info/ directories.
INFO_NAME="eka2l1_libretro.info"

echo "================================================"
echo "  EKA2L1 iOS Libretro Core Build Script"
echo "================================================"

mkdir -p "$BUILD_DIR"

# -----------------------------------------------------------------------------
# Step 0 — Submodule sync.
#
# libretro-common is consumed as a clean upstream submodule
# (https://github.com/Daiuno/libretro-common.git, master). EKA2L1 has plenty
# of other submodules (dynarmic, capstone, fmt, yaml-cpp, ...) that the
# standalone build expects too; one shallow init handles everything.
# -----------------------------------------------------------------------------
echo "[0/6] Syncing git submodules (libretro-common + EKA2L1 externals)..."
if [ -d ".git" ] || [ -f ".git" ]; then
    git submodule update --init --recursive --depth 1 libretro/libretro-common \
        || git submodule update --init --recursive libretro/libretro-common
    # The rest of EKA2L1's externals are mandatory but slow on a clean clone.
    # We only force-update the libretro-common one — leave the others to
    # whatever the user already initialised manually (e.g. via CONTRIBUTING).
fi

# -----------------------------------------------------------------------------
# Step 1 — Pre-build FFmpeg for iOS arm64.
#
# EKA2L1 vendors FFmpeg as prebuilt static archives, but only for Windows,
# macOS-x86_64 and Android. Our iOS path picks the libs up from
# ${BUILD_DIR}/external/ffmpeg/lib so we generate them here first.
# -----------------------------------------------------------------------------
echo "[1/6] Building FFmpeg for iOS (cached if present; auto-rebuild when decoder set changes)..."
bash libretro/build_ffmpeg_ios.sh "$(pwd)/$BUILD_DIR"

# -----------------------------------------------------------------------------
# Step 2 — CMake configure.
# -----------------------------------------------------------------------------
echo "[2/6] Configuring CMake..."
SCRIPTING_CMAKE=ON
case "${EKA2L1_IOS_DISABLE_SCRIPTING:-0}" in
    1|ON|on|YES|yes|TRUE|true)
        SCRIPTING_CMAKE=OFF
        ;;
esac
LUAJIT_JIT_CMAKE=ON
case "${EKA2L1_IOS_DISABLE_LUAJIT_JIT:-0}" in
    1|ON|on|YES|yes|TRUE|true)
        LUAJIT_JIT_CMAKE=OFF
        ;;
esac
if [ "$SCRIPTING_CMAKE" != "ON" ]; then
    LUAJIT_JIT_CMAKE=OFF
fi
LOG_CMAKE=ON
case "${ENABLE_LOG:-true}" in
    0|OFF|off|NO|no|FALSE|false)
        LOG_CMAKE=OFF
        ;;
esac
echo "      Lua scripting: $SCRIPTING_CMAKE (default ON; set EKA2L1_IOS_DISABLE_SCRIPTING=1 to disable)"
echo "      LuaJIT JIT capability: $LUAJIT_JIT_CMAKE (runtime follows eka2l1_cpu_backend; set EKA2L1_IOS_DISABLE_LUAJIT_JIT=1 to compile it out)"
echo "      Logging (spdlog + LOG_* / EKA2L1_LR_LOG): $LOG_CMAKE (set ENABLE_LOG=false to strip from the core)"
cmake \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE=cmake/Toolchains/ios.cmake \
    -DLIBRETRO=ON \
    -DLIBRETRO_ENABLE_SCRIPTING="$SCRIPTING_CMAKE" \
    -DLIBRETRO_IOS_ENABLE_LUAJIT_JIT="$LUAJIT_JIT_CMAKE" \
    -DEKA2L1_BUILD_TOOLS=OFF \
    -DEKA2L1_BUILD_TESTS=OFF \
    -DEKA2L1_ENABLE_SCRIPTING_ABILITY="$SCRIPTING_CMAKE" \
    -DEKA2L1_ENABLE_LOG="$LOG_CMAKE" \
    . -B"$BUILD_DIR"

# -----------------------------------------------------------------------------
# Step 3 — Build.
# -----------------------------------------------------------------------------
echo "[3/6] Compiling eka2l1_libretro..."
CPU_COUNT=$(sysctl -n hw.ncpu)
cmake --build "$BUILD_DIR" --target eka2l1_libretro --config Release -j"$CPU_COUNT"

# Symbian patch DLLs live under src/patch/*/group/ and are staged into
# ${BUILD_DIR}/bin/patch by the CMake custom targets (goommonitor is last in
# the dependency chain). Set EKA2L1_BUILD_PATCH=ON if you have a Symbian SDK
# and want to rebuild them from source instead of using the vendored binaries.
echo "[3.5/6] Staging patch payloads from src/patch..."
cmake --build "$BUILD_DIR" --target goommonitor --config Release -j"$CPU_COUNT"

# -----------------------------------------------------------------------------
# Step 4 — Locate the produced dylib.
# -----------------------------------------------------------------------------
DYLIB="$BUILD_DIR/lib/eka2l1_libretro.dylib"
if [ ! -f "$DYLIB" ]; then
    echo "ERROR: expected output not found at $DYLIB"
    echo "Searching for any produced dylib:"
    find "$BUILD_DIR" -name "*eka2l1*.dylib" -o -name "*eka2l1*.so" || true
    exit 1
fi

# Mach-O exported_symbols_list entries must use the linker symbol name
# (_eka2l1_* for extern "C" FFI). Without this, LuaJIT dlsym fails at runtime.
if [ "$SCRIPTING_CMAKE" = "ON" ]; then
    echo "[3.6/6] Verifying Lua FFI symbol exports..."
    MISSING_EXPORTS=0
    for sym in _eka2l1_log _eka2l1_get_current_symbian_version; do
        if ! nm -gU "$DYLIB" 2>/dev/null | awk '{print $3}' | grep -qx "$sym"; then
            echo "ERROR: required Lua FFI symbol not exported: $sym" >&2
            MISSING_EXPORTS=1
        fi
    done
    if [ "$MISSING_EXPORTS" -ne 0 ]; then
        echo "Hint: libretro/libretro.osx.def must list C FFI symbols with a leading underscore." >&2
        echo "      Re-link after editing the export list, then re-run this script." >&2
        exit 1
    fi
    echo "      OK: _eka2l1_log and _eka2l1_get_current_symbian_version are exported"
fi

# -----------------------------------------------------------------------------
# Step 5 — Assemble the .framework bundle (iOS flat layout).
# -----------------------------------------------------------------------------
echo "[4/6] Packaging $FRAMEWORK_NAME..."
FRAMEWORK_DIR="$BUILD_DIR/$FRAMEWORK_NAME"
rm -rf "$FRAMEWORK_DIR"
mkdir -p "$FRAMEWORK_DIR"

cp "$DYLIB" "$FRAMEWORK_DIR/$TARGET_BINARY"
install_name_tool -id "@rpath/$FRAMEWORK_NAME/$TARGET_BINARY" "$FRAMEWORK_DIR/$TARGET_BINARY"

# Bundle the runtime resources the core looks up via dladdr() at boot:
#   - compat/      (yaml device profiles)
#   - patch/       (compiled Symbian DLL replacements)
#   - scripts/     (Lua compat fixes from src/scripts/ + eka2l1 API from
#                   src/emu/scripting/lua/eka2l1 when scripting is enabled;
#                   documentation under eka2l1/topics/ is not bundled)
#   - Assets/      (default GL shaders + MIDI banks)
#
# IMPORTANT: the data folder is named `Assets/` (capitalised, distinct from
# `Resources/`) and NOT `resources/`. On a case-insensitive HFS+/APFS volume,
# a lowercase `resources/` collides with the macOS framework convention
# `Resources/`, causing `codesign` to switch from iOS flat-bundle rules to
# macOS framework rules (^Resources/, ^Frameworks/, ^MacOS/ ...). iOS-26
# installd then refuses the bundle with the misleading
#   MIInstallerErrorDomain Code=35
#   "Failed to load Info.plist from bundle"
# error because the signing manifest contradicts CFBundlePackageType=FMWK +
# CFBundleSupportedPlatforms=iPhoneOS. libretro_paths.cpp:bootstrap_storage()
# knows about this rename and reads from `Assets/` while still seeding the
# runtime `storage_dir/resources/` directory the engine expects.
#
# Patch payloads are staged from src/patch via the CMake custom targets above.
echo "[4.5/6] Bundling runtime resources..."
if [ -d "miscs/compat" ]; then
    rm -rf "$FRAMEWORK_DIR/compat"
    cp -R "miscs/compat" "$FRAMEWORK_DIR/compat"
fi
if [ -d "src/emu/drivers/resources" ]; then
    rm -rf "$FRAMEWORK_DIR/Assets"
    cp -R "src/emu/drivers/resources" "$FRAMEWORK_DIR/Assets"
fi
if [ -d "$BUILD_DIR/bin/patch" ] && [ -n "$(ls -A "$BUILD_DIR/bin/patch" 2>/dev/null)" ]; then
    rm -rf "$FRAMEWORK_DIR/patch"
    cp -R "$BUILD_DIR/bin/patch" "$FRAMEWORK_DIR/patch"
fi
if [ ! -d "$FRAMEWORK_DIR/patch" ]; then
    echo "WARNING: no patch/ payload was bundled. Some Symbian services may rely on patched DLLs." >&2
elif ! find "$FRAMEWORK_DIR/patch" -iname "*.dll" -print -quit | grep -q .; then
    echo "WARNING: bundled patch/ contains no .dll files; run the goommonitor patch target or set EKA2L1_BUILD_PATCH=ON with a Symbian SDK." >&2
fi
# Lua scripts: match the Android assets layout — eka2l1 API stdlib first, then
# game-specific compat fixes. Compat scripts require('eka2l1.*') modules.
#
# Runtime loads only scripts/*.lua at the folder root (manager.cpp) plus
# require('eka2l1.*') modules (*.lua under scripts/eka2l1/, including ipc/).
# topics/ is LDoc/GDB/IDA documentation (markdown + PNG screenshots) and is
# never imported by the engine — omit it so the framework does not ship
# developer screenshots. Do not strip Assets/ (GL shaders + MIDI banks),
# compat/, or patch/.
strip_non_runtime_script_docs() {
    local scripts_root="$1"
    [ -d "$scripts_root" ] || return 0
    rm -rf "$scripts_root/eka2l1/topics"
    find "$scripts_root" \( \
        -iname '*.png' -o -iname '*.jpg' -o -iname '*.jpeg' -o \
        -iname '*.gif' -o -iname '*.webp' -o -iname '*.bmp' \
    \) -delete
}

if [ "$SCRIPTING_CMAKE" = "ON" ]; then
    EKA2L1_LUA_SRC="src/emu/scripting/lua/eka2l1"
    rm -rf "$FRAMEWORK_DIR/scripts"
    mkdir -p "$FRAMEWORK_DIR/scripts"
    if [ -d "$BUILD_DIR/bin/scripts" ] && [ -n "$(ls -A "$BUILD_DIR/bin/scripts" 2>/dev/null)" ]; then
        cp -R "$BUILD_DIR/bin/scripts/." "$FRAMEWORK_DIR/scripts/"
    fi
    # Always refresh the eka2l1 stdlib from source; staged copies can lag behind
    # libretro FFI changes in common.lua. Remove first — cp -R into an existing
    # scripts/eka2l1/ would nest scripts/eka2l1/eka2l1/ on macOS.
    if [ -d "$EKA2L1_LUA_SRC" ]; then
        rm -rf "$FRAMEWORK_DIR/scripts/eka2l1"
        mkdir -p "$FRAMEWORK_DIR/scripts/eka2l1"
        # Copy stdlib lua (and ipc/) but not topics/ documentation.
        rsync -a --exclude 'topics/' "$EKA2L1_LUA_SRC/" "$FRAMEWORK_DIR/scripts/eka2l1/"
    fi
fi
if [ -d "src/scripts" ] && [ -n "$(ls -A "src/scripts" 2>/dev/null)" ]; then
    mkdir -p "$FRAMEWORK_DIR/scripts"
    cp -R "src/scripts/." "$FRAMEWORK_DIR/scripts/"
fi
strip_non_runtime_script_docs "$FRAMEWORK_DIR/scripts"

cat > "$FRAMEWORK_DIR/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>English</string>
    <key>CFBundleExecutable</key>
    <string>eka2l1.libretro</string>
    <key>CFBundleIdentifier</key>
    <string>com.eka2l1.libretro</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>eka2l1.libretro</string>
    <key>CFBundlePackageType</key>
    <string>FMWK</string>
    <key>CFBundleShortVersionString</key>
    <string>0.0.1</string>
    <key>CFBundleVersion</key>
    <string>1.0.0</string>
    <key>CFBundleSignature</key>
    <string>????</string>
    <key>NSPrincipalClass</key>
    <string></string>
    <key>CFBundleSupportedPlatforms</key>
    <array>
        <string>iPhoneOS</string>
    </array>
    <key>MinimumOSVersion</key>
    <string>13.0</string>
</dict>
</plist>
PLIST

# Sanity-check the plist so we never ship a malformed Info.plist (this is
# the single biggest reason installd rejects an embedded framework with
# `MIInstallerErrorDomain Code=35 / PackageInspectionFailed`).
if ! plutil -lint "$FRAMEWORK_DIR/Info.plist"; then
    echo "Generated Info.plist is malformed!" >&2
    exit 1
fi

echo "[5/6] Ad-hoc signing..."
# Sign the whole bundle (NOT just the binary) so that compat/, Assets/, ...
# get recorded in _CodeSignature/CodeResources. Matching Vita3K's
# build_ios_libretro.sh, which produces a framework that installs cleanly
# on iOS 18 / iOS 26 devices.
rm -rf "$FRAMEWORK_DIR/_CodeSignature"
codesign --force --deep --sign - "$FRAMEWORK_DIR"

# -----------------------------------------------------------------------------
# Step 6 — Emit libretro core-info file next to the framework.
# -----------------------------------------------------------------------------
echo "[6/6] Generating $INFO_NAME..."
INFO_PATH="$BUILD_DIR/$INFO_NAME"

cat > "$INFO_PATH" <<INFO
# Software Information
display_name = "Nokia - Symbian / N-Gage (EKA2L1)"
authors = "EKA2L1 Team"
supported_extensions = "sis|sisx|n-gage|nge|app"
corename = "EKA2L1"
categories = "Emulator"
license = "GPLv3"
permissions = ""
display_version = "0.0.1-git"

# Hardware Information
manufacturer = "Nokia"
systemname = "Symbian / N-Gage"
systemid = "symbian"

# Libretro Features
database = "Nokia - N-Gage"
supports_no_game = "false"
savestate = "false"
cheats = "false"
input_descriptors = "true"
memory_descriptors = "false"
libretro_saves = "true"
core_options = "true"
core_options_version = "2.0"
load_subsystem = "false"
hw_render = "true"
required_hw_api = "OpenGLES >= 3.0"
needs_fullpath = "true"
disk_control = "false"
is_experimental = "true"

# Firmware / BIOS
firmware_count = 0

notes = "(!) Symbian storage root is the path you pass as save_dir (or via retro_eka2l1_set_storage_paths) — it must already contain drives/, roms/, compat/, etc. (copy from standalone EKA2L1 / Android).|(!) Content path: .sis/.sisx/.n-gage (install+run package; .n-gage = N-Gage 2.0 on S60v3+), a folder (N-Gage 1.0 game-card dump with system/apps/), 'ngage:/abs/folder', or 'uid:0xXXXXXXXX' (launch installed app).|(!) CPU: dyncom default; dynarmic JIT needs iOS 26+ StikDebug."

description = "Port of the EKA2L1 Symbian OS / N-Gage emulator to libretro. Exposes a Symbian-specific extension surface (retro_eka2l1_*) so a custom RetroArch frontend can enumerate installed devices and apps, install ROM/RPKG/SIS images, and launch apps by UID — matching what the EKA2L1 Android client offers. Standard libretro callbacks handle HW OpenGLES3 video, audio_batch and RetroPad input."
INFO

echo ""
echo "================================================"
echo "SUCCESS: $FRAMEWORK_DIR"
echo "         $INFO_PATH"
echo "================================================"
ls -lh "$FRAMEWORK_DIR/$TARGET_BINARY" "$INFO_PATH"
echo ""
echo "Architecture:"
file   "$FRAMEWORK_DIR/$TARGET_BINARY"
echo ""
echo "Exported retro_* symbols:"
nm -gU "$FRAMEWORK_DIR/$TARGET_BINARY" 2>/dev/null | grep -E " _retro_" | head -40
if [ "$SCRIPTING_CMAKE" = "ON" ]; then
    echo ""
    echo "Exported Lua FFI symbols:"
    nm -gU "$FRAMEWORK_DIR/$TARGET_BINARY" 2>/dev/null | grep -E " _eka2l1_(log|get_current_symbian_version)$"
fi
echo ""
echo "Signature:"
codesign -dv "$FRAMEWORK_DIR/$TARGET_BINARY" 2>&1 | head -5
echo ""
echo "Next steps:"
echo "  1. Copy $FRAMEWORK_NAME into your RetroArch-iOS or ManicEmu Cores/ dir"
echo "  2. Copy $INFO_NAME into your RetroArch info/ dir (modules/info on iOS)"
echo "  3. In RetroArch iOS, pick 'Load Core' -> 'EKA2L1'"
