#
# Copyright 2026 Toyota Connected North America
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
cmake_minimum_required(VERSION 3.22)
project(shadertoy_view CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# ivi-homescreen's libihs_shared: linked so the engine can publish itself as an
# ihs_pv platform view (ihs_pv_register_factory / _egl_context / _negotiate /
# _submit). Point STV_IHS_DIR at a checkout that has been built.
if(NOT STV_IHS_DIR)
    set(STV_IHS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../ivi-homescreen)
endif()
if(NOT STV_IHS_BUILD_DIR)
    set(STV_IHS_BUILD_DIR ${STV_IHS_DIR}/build)
endif()

# NO_CMAKE_FIND_ROOT_PATH: a cross toolchain file typically sets
# CMAKE_FIND_ROOT_PATH_MODE_LIBRARY to ONLY, which would confine this search to
# the sysroot. libihs_shared is not part of the sysroot — it comes from an
# ivi-homescreen build for the target — so the literal paths below have to be
# searched as given. Pre-setting -DIHS_SHARED_LIB=<path> also works and skips
# the search entirely.
find_library(IHS_SHARED_LIB ihs_shared
        PATHS ${STV_IHS_BUILD_DIR}/shared ${STV_IHS_BUILD_DIR}/shell/lib
              ${STV_IHS_BUILD_DIR}
        NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
if(NOT IHS_SHARED_LIB)
    message(FATAL_ERROR
            "libihs_shared not found under ${STV_IHS_BUILD_DIR}. Build "
            "ivi-homescreen there, or set -DSTV_IHS_DIR / -DSTV_IHS_BUILD_DIR.")
endif()
# ihs_export.h is generated into the build tree, so both include roots matter.
if(NOT EXISTS ${STV_IHS_DIR}/shared/include/ihs/platform_view.h)
    message(FATAL_ERROR
            "ihs/platform_view.h not found under ${STV_IHS_DIR}/shared/include; "
            "set -DSTV_IHS_DIR to an ivi-homescreen checkout.")
endif()

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(STV_EGL REQUIRED IMPORTED_TARGET egl)
pkg_check_modules(STV_GLES REQUIRED IMPORTED_TARGET glesv2)
pkg_check_modules(STV_GBM REQUIRED IMPORTED_TARGET gbm)
pkg_check_modules(STV_DRM REQUIRED IMPORTED_TARGET libdrm)

# ── shadertoy-cxx ──────────────────────────────────────────────────────────
#
# Pinned by revision, matching the wrap discipline the meson consumers use.
#
# The pin must be at or after e81be4927d70, which is where everything this
# plugin depends on is present:
#   477eaa47456c  GlRenderer::SetOutputFramebuffer — before it the Image pass
#                 hard-bound framebuffer 0, and the GL engine thread runs on a
#                 surfaceless context that has no default framebuffer, so every
#                 view rendered to nothing, silently.
#   07ca11d6c7b9  VkOffscreenRenderer — the Vulkan producer renders through it.
#   e81be4927d70  VkOffscreenRenderer no longer calls vkDeviceWaitIdle on the
#                 shell's device at teardown, which the ihs_pv ABI forbids.
include(FetchContent)
set(STV_SHADERTOY_CXX_REPO "https://github.com/jwinarske/shadertoy-cxx.git"
        CACHE STRING "shadertoy-cxx git remote")
set(STV_SHADERTOY_CXX_TAG "e81be4927d70"
        CACHE STRING "shadertoy-cxx revision to pin")

# Both back-ends: the plugin picks one at runtime by probing which native
# context the active ivi-homescreen backend answers with.
#
# SHADERTOY_GLSLANG_LINK is left at AUTO: shadertoy-cxx links glslang when the
# build can find it and otherwise shells out to glslangValidator/glslc, saying
# which at configure time. That distinction is the difference between a missing
# compiler being a build error and it being four black views on the target, so
# read the configure output rather than assuming. A cross build only links it
# if glslang is in the sysroot — it is not in the aarch64 one today, so those
# builds still need glslangValidator installed on the device.
set(SHADERTOY_GL ON CACHE STRING "" FORCE)
set(SHADERTOY_VULKAN ON CACHE STRING "" FORCE)
set(SHADERTOY_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)

FetchContent_Declare(shadertoy_cxx
        GIT_REPOSITORY ${STV_SHADERTOY_CXX_REPO}
        GIT_TAG ${STV_SHADERTOY_CXX_TAG})
FetchContent_MakeAvailable(shadertoy_cxx)

# ── The engine .so ─────────────────────────────────────────────────────────
add_library(shadertoy_view SHARED
        src/stv_api.cc
        src/stv_ihs_pv.cc
        src/stv_gl_engine.cc
        src/stv_shared_audio.cc
        src/dmabuf_ring.cc
        src/stv_vk_export.cc
        src/stv_vk_producer.cc)

target_include_directories(shadertoy_view PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        # ihs_pv plugin ABI (ihs/platform_view.h) + its generated ihs_export.h.
        ${STV_IHS_DIR}/shared/include
        ${STV_IHS_BUILD_DIR}/shared/include)

target_link_libraries(shadertoy_view PRIVATE
        shadertoy-cxx::shadertoy
        ${IHS_SHARED_LIB}
        PkgConfig::STV_EGL
        PkgConfig::STV_GLES
        PkgConfig::STV_GBM
        PkgConfig::STV_DRM
        Threads::Threads)

target_compile_options(shadertoy_view PRIVATE -Wall -Wextra)

# Only the stv_* entry points are public; shadertoy-cxx and everything else
# stays internal to the library.
set_target_properties(shadertoy_view PROPERTIES
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        OUTPUT_NAME shadertoy_view)

# The visibility preset only covers this target's own objects. shadertoy-cxx is
# linked in as a static library built without it, so its vendored stb_image
# symbols would otherwise be re-exported and could collide with another copy of
# stb_image in the embedder's process. The version script is what actually
# holds the export surface to stv_*.
set(STV_VERSION_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/shadertoy_view.map)
target_link_options(shadertoy_view PRIVATE
        "-Wl,--version-script=${STV_VERSION_SCRIPT}")
set_target_properties(shadertoy_view PROPERTIES
        LINK_DEPENDS ${STV_VERSION_SCRIPT})
