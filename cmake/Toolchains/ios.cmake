# EKA2L1 iOS arm64 toolchain (for the libretro core).
#
# Heavily inspired by ppsspp/cmake/Toolchains/ios.cmake and Vita3K's iOS
# toolchain. Sets up a cross-compile environment producing an iPhoneOS
# arm64 dylib. The dylib is then packaged as `eka2l1.libretro.framework`
# by build_ios.sh at the repository root.
#
# Usage:
#   cmake -DCMAKE_TOOLCHAIN_FILE=cmake/Toolchains/ios.cmake -DLIBRETRO=ON ...
#
# Variables exposed:
#   IOS_PLATFORM = OS (default) | SIMULATOR
#   CMAKE_IOS_SDK_ROOT = auto (xcrun) | <custom SDK path>

set(MOBILE_DEVICE ON)
set(USING_GLES3 ON)
set(IPHONEOS_DEPLOYMENT_TARGET 13.0)

set(CMAKE_SYSTEM_NAME      iOS)
set(CMAKE_SYSTEM_VERSION   ${IPHONEOS_DEPLOYMENT_TARGET})
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(IOS                    ON)
set(CMAKE_CROSSCOMPILING   ON)
set(CMAKE_MACOSX_BUNDLE    YES)

if(NOT DEFINED IOS_PLATFORM)
    set(IOS_PLATFORM "OS")
endif()
set(IOS_PLATFORM ${IOS_PLATFORM} CACHE STRING "Type of iOS platform to build for (OS/SIMULATOR)")

if(IOS_PLATFORM STREQUAL "OS")
    set(IOS_SDK_NAME "iphoneos")
    set(IOS_ARCH "arm64")
elseif(IOS_PLATFORM STREQUAL "SIMULATOR")
    set(IOS_SDK_NAME "iphonesimulator")
    set(IOS_ARCH "arm64")
else()
    message(FATAL_ERROR "Unsupported IOS_PLATFORM value: '${IOS_PLATFORM}'. Use OS or SIMULATOR.")
endif()

if(NOT CMAKE_IOS_SDK_ROOT)
    execute_process(
        COMMAND xcrun --sdk ${IOS_SDK_NAME} --show-sdk-path
        OUTPUT_VARIABLE CMAKE_IOS_SDK_ROOT
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    message(STATUS "Toolchain using default iOS SDK: ${CMAKE_IOS_SDK_ROOT}")
endif()
set(CMAKE_IOS_SDK_ROOT ${CMAKE_IOS_SDK_ROOT} CACHE PATH "Location of the selected iOS SDK")

set(CMAKE_OSX_SYSROOT           ${CMAKE_IOS_SDK_ROOT}             CACHE PATH   "iOS sysroot")
set(CMAKE_OSX_ARCHITECTURES     "${IOS_ARCH}"                     CACHE STRING "iOS build architecture")
set(CMAKE_OSX_DEPLOYMENT_TARGET "${IPHONEOS_DEPLOYMENT_TARGET}"   CACHE STRING "iOS deployment target")

# Bitcode was deprecated and removed in Xcode 14+ / iOS 17 SDK; the
# `-fembed-bitcode-marker` argument is silently dropped by clang but mis-parsed
# by the linker as a filename when the SDK no longer recognises bitcode. We
# leave it out entirely so the toolchain works on both legacy (Xcode 13) and
# current (Xcode 16/17/26) host installations.
set(CMAKE_C_FLAGS   "${CMAKE_C_FLAGS}   -mios-version-min=${IPHONEOS_DEPLOYMENT_TARGET}")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -stdlib=libc++ -mios-version-min=${IPHONEOS_DEPLOYMENT_TARGET} -faligned-allocation")

# Ensure all link steps also request the right deployment target. CMake
# normally derives this from CMAKE_OSX_DEPLOYMENT_TARGET, but some sub-targets
# (e.g. dynarmic) start their own try_compile probes that don't pick it up.
foreach(_link_var EXE_LINKER_FLAGS SHARED_LINKER_FLAGS MODULE_LINKER_FLAGS)
    set(CMAKE_${_link_var} "${CMAKE_${_link_var}} -mios-version-min=${IPHONEOS_DEPLOYMENT_TARGET}")
endforeach()

set(CMAKE_XCODE_ATTRIBUTE_CLANG_CXX_LIBRARY "libc++")
set(CMAKE_XCODE_ATTRIBUTE_IPHONEOS_DEPLOYMENT_TARGET ${IPHONEOS_DEPLOYMENT_TARGET})

if(NOT COMMAND set_xcode_property)
    macro(set_xcode_property TARGET XCODE_PROPERTY XCODE_VALUE XCODE_RELVERSION)
        set(_xcode_relversion "${XCODE_RELVERSION}")
        if(_xcode_relversion STREQUAL "All" OR _xcode_relversion STREQUAL "all")
            set_property(TARGET ${TARGET} PROPERTY
                XCODE_ATTRIBUTE_${XCODE_PROPERTY} "${XCODE_VALUE}")
        else()
            set_property(TARGET ${TARGET} PROPERTY
                XCODE_ATTRIBUTE_${XCODE_PROPERTY}[variant=${_xcode_relversion}] "${XCODE_VALUE}")
        endif()
    endmacro()
endif()

add_definitions(-DGL_ETC1_RGB8_OES=0 -U__STRICT_ANSI__)

set(CMAKE_ASM_FLAGS "" CACHE STRING "" FORCE)
foreach(arch ${IOS_ARCH})
    set(CMAKE_ASM_FLAGS "${CMAKE_ASM_FLAGS} -arch ${arch}" CACHE STRING "" FORCE)
endforeach()

set(CMAKE_FIND_ROOT_PATH ${CMAKE_IOS_SDK_ROOT} ${CMAKE_PREFIX_PATH} CACHE STRING "iOS find root")
set(CMAKE_FIND_FRAMEWORK FIRST)
set(CMAKE_SYSTEM_FRAMEWORK_PATH
    ${CMAKE_IOS_SDK_ROOT}/System/Library/Frameworks
    ${CMAKE_IOS_SDK_ROOT}/System/Library/PrivateFrameworks
    ${CMAKE_IOS_SDK_ROOT}/Developer/Library/Frameworks
)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
