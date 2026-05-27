cmake_minimum_required(VERSION 3.8)

project (EKA2L1)

# Clang 14 is required to compile nicely with C++ 20
set (CMAKE_CXX_STANDARD 20)

option(EKA2L1_BUILD_TOOLS "Build EKA2L1's tool" ON)
option(EKA2L1_BUILD_TESTS "Build EKA2L1's tests" ON)
option(EKA2L1_ENABLE_SCRIPTING_ABILITY "Enable to script with Python or Lua" ON)
option(EKA2L1_ENABLE_UNEXPECTED_EXCEPTION_HANDLER "Enable EKA2L1 to dump unexpected exception" OFF)
option(EKA2L1_BUILD_VULKAN_BACKEND "Build Vulkan backend" OFF)
option(EKA2L1_DEPLOY_DMG "Deploy EKA2L1 as .dmg" OFF)
option(EKA2L1_BUILD_PATCH "Enable building Symbian's DLL patches using Symbian SDK" OFF)
option(EKA2L1_ENABLE_DISCORD_RICH_PRESENCE "Enable support for Discord Rich Presence" OFF)
# Libretro core mode. When ON, the build produces a libretro module (eka2l1_libretro)
# instead of the standalone Qt application. Tooling, tests, Qt UI, SDL2-backed
# input/window/audio drivers and FFmpeg/Cubeb are skipped and replaced by stubs
# that integrate with the frontend (RetroArch) via libretro callbacks.
option(LIBRETRO "Set to ON to generate the libretro target" OFF)
option(LIBRETRO_ENABLE_SCRIPTING "Enable Lua scripting in libretro builds" ON)
option(LIBRETRO_IOS_ENABLE_LUAJIT_JIT "Enable LuaJIT JIT capability in iOS libretro builds" ON)
# When OFF, LOG_* / EKA2L1_LR_LOG become no-ops and spdlog is not linked (smaller iOS core).
option(EKA2L1_ENABLE_LOG "Enable spdlog-based engine logging and libretro log macros" ON)

if(NOT EKA2L1_ENABLE_LOG)
    add_compile_definitions(DISABLE_LOGGING)
endif()

if(LIBRETRO)
    add_compile_definitions(__LIBRETRO__=1 LIBRETRO=1 EKA2L1_LIBRETRO=1)
    set(EKA2L1_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    set(EKA2L1_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    if(LIBRETRO_ENABLE_SCRIPTING)
        set(EKA2L1_ENABLE_SCRIPTING_ABILITY ON CACHE BOOL "" FORCE)
    else()
        set(EKA2L1_ENABLE_SCRIPTING_ABILITY OFF CACHE BOOL "" FORCE)
    endif()
    set(EKA2L1_BUILD_PATCH OFF CACHE BOOL "" FORCE)
    set(EKA2L1_ENABLE_DISCORD_RICH_PRESENCE OFF CACHE BOOL "" FORCE)
    # The vendored copies of {fmt} (used directly + transitively through
    # spdlog and dynarmic) predate Clang 16's stricter `consteval` evaluation
    # of FMT_STRING macros. Forcing FMT_USE_CONSTEVAL=0 disables the broken
    # static check at the cost of slightly weaker format-string validation;
    # see the gating block in src/external/fmt/include/fmt/base.h. Do NOT
    # also set FMT_ENFORCE_COMPILE_STRING because fmt checks it with #ifdef
    # (truthy regardless of value) and that would fire a static_assert.
    add_compile_definitions(FMT_USE_CONSTEVAL=0)
endif()

set (CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
set (ROOT ${CMAKE_CURRENT_SOURCE_DIR})

find_program(CCACHE_PROGRAM ccache)
if(CCACHE_PROGRAM)
    set(CMAKE_C_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
    set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")

    message("Using CCache for building")
endif()

if (MSVC)
    add_definitions(-D_CRT_SECURE_NO_DEPRECATE)
    add_definitions(-D_CRT_NONSTDC_NO_DEPRECATE)
    add_definitions(-D_DISABLE_VECTOR_ANNOTATION)
endif(MSVC)

if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    add_compile_options(-Wno-error)
endif()

if (EKA2L1_BUILD_VULKAN_BACKEND)
    set (BUILD_WITH_VULKAN 1)
else()
    set (BUILD_WITH_VULKAN 0)
endif()

if (EKA2L1_ENABLE_SCRIPTING_ABILITY)
    set (ENABLE_SCRIPTING 1)
endif(EKA2L1_ENABLE_SCRIPTING_ABILITY)

if (CI)
    set (BUILD_FOR_USER 1)
endif (CI)

set (ENABLE_SEH_HANDLER 0)

if (EKA2L1_ENABLE_UNEXPECTED_EXCEPTION_HANDLER)
    set(ENABLE_SEH_HANDLER 1)
endif (EKA2L1_ENABLE_UNEXPECTED_EXCEPTION_HANDLER)

if (EKA2L1_ENABLE_DISCORD_RICH_PRESENCE AND NOT ANDROID AND NOT (CMAKE_CXX_COMPILER_ID STREQUAL "GNU"))
    set(ENABLE_DISCORD_RICH_PRESENCE 1)
else()
    set(ENABLE_DISCORD_RICH_PRESENCE 0)
endif()

# Patch payloads are copied/built into ${CMAKE_BINARY_DIR}/bin/patch for every
# configuration (including libretro). iOS packaging reads from there.
add_subdirectory(src/patch)
add_subdirectory(src/external)
add_subdirectory(src/emu)

if (EKA2L1_BUILD_TOOLS)
    add_subdirectory(src/tools)
endif()

if (EKA2L1_BUILD_TESTS)
    enable_testing()
    add_subdirectory(src/tests)
endif()

if (LIBRETRO)
    add_subdirectory(libretro)
endif()
