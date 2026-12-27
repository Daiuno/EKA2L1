# EKA2L1 Libretro Core
#
# This target wraps the EKA2L1 emulator engine as a libretro dynamic library.
# It is built on top of the existing EKA2L1 subsystem targets (`epoc`,
# `epockern`, `cpu`, `drivers`, ...) and exposes the 18 mandatory libretro
# API functions plus a small Symbian-specific extension surface.
#
# Output:
#   - eka2l1_libretro.dylib / .so / .dll
#   On iOS this dylib is packaged as `eka2l1.libretro.framework` by
#   build_ios.sh at the repository root.

cmake_minimum_required(VERSION 3.22)

set(LIBRETRO_CORE_SOURCES
    libretro.cpp
    libretro_paths.cpp
    libretro_input.cpp
    libretro_audio.cpp
    libretro_video.cpp
    libretro_options.cpp
    libretro_emu_window.cpp
    libretro_frontend_stubs.cpp
    libretro_extension.cpp
    libretro_engine.cpp
    libretro_host.cpp
    libretro_throttle.cpp
    libretro_screen.cpp
    libretro_scripting_ffi.cpp
)

set(LIBRETRO_CORE_HEADERS
    libretro_core_options.h
    libretro_paths.h
    libretro_input.h
    libretro_audio.h
    libretro_video.h
    libretro_options.h
    libretro_emu_window.h
    libretro_internal.h
    libretro_eka2l1.h
    libretro_host.h
    libretro_throttle.h
    libretro_screen.h
)

# iOS/tvOS frameworks must be MH_DYLIB (CMake SHARED / -dynamiclib).
# MODULE is -bundle (MH_BUNDLE): App Store rejects it as a standalone
# plugin (codes 90210 / 90171 / 90124). macOS RetroArch still wants MODULE.
if(APPLE AND IOS)
    add_library(eka2l1_libretro SHARED
        ${LIBRETRO_CORE_SOURCES}
        ${LIBRETRO_CORE_HEADERS}
    )
else()
    add_library(eka2l1_libretro MODULE
        ${LIBRETRO_CORE_SOURCES}
        ${LIBRETRO_CORE_HEADERS}
    )
endif()

# ---------------------------------------------------------------------------
# iOS-specific sources: JIT permission handshake, Symbian font helpers etc.
# ---------------------------------------------------------------------------
if(APPLE AND IOS)
    target_link_libraries(eka2l1_libretro PRIVATE
        "-framework Foundation"
        "-framework QuartzCore"
        "-framework OpenGLES"
        "-framework UIKit"
        "-framework CoreGraphics"
        "-framework CoreFoundation"
    )
    # IOKit is not in the tvOS SDK. iOS still links it for the JIT probe.
    if(NOT (CMAKE_SYSTEM_NAME STREQUAL "tvOS" OR TVOS))
        target_link_libraries(eka2l1_libretro PRIVATE "-framework IOKit")
    endif()
endif()

# ---------------------------------------------------------------------------
# libretro-common (clean upstream submodule, master branch of
# https://github.com/Daiuno/libretro-common.git). It's exposed via an
# INTERFACE library so its include directory is *appended* AFTER all the
# EKA2L1 engine PUBLIC includes. Otherwise libretro-common's `vfs/vfs.h`
# would shadow EKA2L1's `src/emu/vfs/include/vfs/vfs.h` and the kernel
# headers would fail to find `symfile` / `drive_action`.
# ---------------------------------------------------------------------------
target_include_directories(eka2l1_libretro PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/external/stb
)

add_library(eka2l1_libretro_headers INTERFACE)
target_include_directories(eka2l1_libretro_headers INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/libretro-common/include
)

# ---------------------------------------------------------------------------
# Compile flags / definitions
# ---------------------------------------------------------------------------
target_compile_features(eka2l1_libretro PRIVATE cxx_std_20)

target_compile_definitions(eka2l1_libretro PRIVATE
    EKA2L1_LIBRETRO=1
    HAVE_LIBRETRO_VFS=1
)

# Hide non-exported symbols on ELF/Mach-O to keep the library lean.
if(NOT MSVC)
    target_compile_options(eka2l1_libretro PRIVATE
        -fvisibility=hidden
        -fvisibility-inlines-hidden
        -Wno-error
    )
endif()

# Apple exported-symbols whitelist (Mach-O equivalent of a `.def` file).
if(APPLE)
    set(LIBRETRO_EXPORTS_DEF "${CMAKE_CURRENT_SOURCE_DIR}/libretro.osx.def")
    if(EXISTS "${LIBRETRO_EXPORTS_DEF}")
        set_target_properties(eka2l1_libretro PROPERTIES
            LINK_FLAGS "-Wl,-exported_symbols_list,${LIBRETRO_EXPORTS_DEF}")
    endif()
endif()

# ---------------------------------------------------------------------------
# Link against the EKA2L1 subsystem libraries.
#
# The standalone Qt/Android frontends both ultimately link the same set of
# `epoc*` and `cpu` targets we link below; iterating over a list and only
# wiring up targets that actually exist keeps the file forward-compatible
# with feature toggles (scripting, FFmpeg DSP, ...).
# ---------------------------------------------------------------------------
set(EKA2L1_ENGINE_LIBS
    common
    config
    cpu
    drivers
    epoc            # system/
    epockern        # kernel/
    epoctiming      # kernel/ (timing)
    epocpkg         # package/
    epocservs       # services/
    epocio          # vfs/
    epocmem         # mem/
    epocloader      # loader/
    epocutils       # utils/
    bridge
    disasm
    epocdispatch
    gdbstub
    epocldd
    j2me
)

foreach(lib ${EKA2L1_ENGINE_LIBS})
    if(TARGET ${lib})
        target_link_libraries(eka2l1_libretro PRIVATE ${lib})
    endif()
endforeach()

# Required externals that ship with EKA2L1 and don't need iOS-special handling
# (they're either header-only or pure C/C++ that builds for any Clang target).
set(EKA2L1_LIBRETRO_EXTLIBS yaml-cpp sqlite3 fmt pugixml miniz xxHash lunasvg freetype
    capstone-static mbedcrypto mbedtls mbedx509 glm glad libtess2 thread-pool re2 uvw)
if(EKA2L1_ENABLE_LOG)
    list(APPEND EKA2L1_LIBRETRO_EXTLIBS spdlog)
endif()
foreach(extlib ${EKA2L1_LIBRETRO_EXTLIBS})
    if(TARGET ${extlib})
        target_link_libraries(eka2l1_libretro PRIVATE ${extlib})
    endif()
endforeach()

if(TARGET dynarmic)
    target_link_libraries(eka2l1_libretro PRIVATE dynarmic)
endif()

# Linked LAST so its include path ends up after all engine PUBLIC includes
# — preventing `libretro-common/include/vfs/vfs.h` from shadowing EKA2L1's
# own `vfs/vfs.h`.
target_link_libraries(eka2l1_libretro PRIVATE eka2l1_libretro_headers)

# ---------------------------------------------------------------------------
# Output naming:  eka2l1_libretro.<ext>  (no `lib` prefix, libretro convention)
# ---------------------------------------------------------------------------
set_target_properties(eka2l1_libretro PROPERTIES
    PREFIX ""
    OUTPUT_NAME "eka2l1_libretro"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
)

if(APPLE)
    set_target_properties(eka2l1_libretro PROPERTIES SUFFIX ".dylib")
    if(IOS)
        set_target_properties(eka2l1_libretro PROPERTIES
            MACOSX_RPATH ON
            BUILD_WITH_INSTALL_RPATH ON
            INSTALL_NAME_DIR "@rpath"
        )
    endif()
elseif(WIN32)
    set_target_properties(eka2l1_libretro PROPERTIES SUFFIX ".dll")
else()
    set_target_properties(eka2l1_libretro PROPERTIES SUFFIX ".so")
endif()

message(STATUS "eka2l1_libretro: target configured (iOS=${IOS}, APPLE=${APPLE})")
