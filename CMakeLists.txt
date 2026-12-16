# This file is part of the FidelityFX SDK.
#
# Copyright (C) 2024 Advanced Micro Devices, Inc.
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files(the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions :
#
# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
# THE SOFTWARE.
#
# SPDX-FileCopyrightText: Copyright 2025-2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.23)
message(STATUS "Start configure neural-graphics-sdk-for-game-engines")
project (neural_graphics_sdk)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON CACHE BOOL "Export compilation database for single-config generators")
endif()

include(sdk/cmake/release_build.cmake)

# FFX_GRAPHICS_API is the graphics API: VK, DX12, etc.
# FFX_OS_NAME is the operation system name: LINUX, WINDOWS, ANDROID, etc.
# FFX_ARCH_NAME is the architecture: X64, ARM, etc.
# FFX_PLATFORM_NAME is {FFX_OS_NAME}_{FFX_ARCH_NAME}: LINUX_X64, ANROID_ARM, etc.
# FFX_API_BACKEND is {FFX_GRAPHICS_API}_{FFX_PLATFORM_NAME}: VK_LINUX_X64, VK_ANROID_ARM, DX12_WINDOWS_X64, etc.
set(FFX_GRAPHICS_API "Unknown")
set(FFX_OS_NAME "Unknown")
set(FFX_ARCH_NAME "Unknown")
if(NOT DEFINED FFX_API_BACKEND)
    message(WARNING "The FFX_API_BACKEND is not provided, using vk_windows_x64 as default value.")
    set(FFX_API_BACKEND vk_windows_x64)
endif()

string(TOLOWER "${FFX_API_BACKEND}" FFX_API_BACKEND)
message(STATUS "FFX_API_BACKEND=${FFX_API_BACKEND}")
message(STATUS "Parse the FFX_GRAPHICS_API, FFX_OS_NAME, and FFX_ARCH_NAME from the FFX_API_BACKEND")
string(REGEX MATCH "^([A-Za-z0-9]+)_([A-Za-z0-9]+)_([A-Za-z0-9]+)$" _match "${FFX_API_BACKEND}")
if(_match)
    string(REGEX REPLACE "^([A-Za-z0-9]+)_([A-Za-z0-9]+)_([A-Za-z0-9]+)$" "\\1" FFX_GRAPHICS_API "${FFX_API_BACKEND}")
    string(REGEX REPLACE "^([A-Za-z0-9]+)_([A-Za-z0-9]+)_([A-Za-z0-9]+)$" "\\2" FFX_OS_NAME "${FFX_API_BACKEND}")
    string(REGEX REPLACE "^([A-Za-z0-9]+)_([A-Za-z0-9]+)_([A-Za-z0-9]+)$" "\\3" FFX_ARCH_NAME "${FFX_API_BACKEND}")
    set(FFX_PLATFORM_NAME "${FFX_OS_NAME}_${FFX_ARCH_NAME}")
else()
    message(FATAL_ERROR "Unsupported FFX_API_BACKEND: ${FFX_API_BACKEND}")
endif()

set(SDK_LIB_NAME ngsdk_${FFX_PLATFORM_NAME})

message(STATUS "API: ${FFX_GRAPHICS_API}, OS: ${FFX_OS_NAME}, ARCH: ${FFX_ARCH_NAME}")

# some architecture verification
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    message(STATUS "Detected x64 architecture")
    if(NOT FFX_ARCH_NAME STREQUAL "x64")
        message(FATAL_ERROR "The target architecture is ${CMAKE_SYSTEM_PROCESSOR} which does not match FFX_ARCH_NAME")
    endif()
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm|armv7l|aarch64|arm64)$")
    message(STATUS "Detected arm architecture")
    if(NOT FFX_ARCH_NAME STREQUAL "arm")
        message(FATAL_ERROR "The target architecture is ${CMAKE_SYSTEM_PROCESSOR} which does not match FFX_ARCH_NAME")
    endif()
else()
    message(STATUS "Unknown architecture: ${CMAKE_SYSTEM_PROCESSOR}")
endif()

# some operating system verfication
if(WIN32)
    set(WINDOWS TRUE)
    message("++ Building for Windows")
    add_definitions(-DFFX_PLATFORM_WINDOWS=1)
    if(NOT FFX_OS_NAME STREQUAL "windows")
        message(FATAL_ERROR "The targeted OS does not match FFX_API_BACKEND")
    endif()

    # unusual os + arch warning
    if(NOT FFX_ARCH_NAME STREQUAL "x64")
		message(WARNING "The architecture of windows is usually 'x64', while FFX_ARCH_NAME=${FFX_ARCH_NAME}")
	endif()
elseif(APPLE)
    set(MACOS TRUE)
    message("++ Building for MacOS")
    if(NOT FFX_OS_NAME STREQUAL "macos")
        message(FATAL_ERROR "The targeted OS does not match FFX_API_BACKEND")
    endif()
elseif(ANDROID)
    set(ANDROID TRUE)
    message("++ Building for Android")
    add_definitions(-DFFX_PLATFORM_ANDROID=1)
    if(NOT FFX_OS_NAME STREQUAL "android")
        message(FATAL_ERROR "The targeted OS does not match FFX_API_BACKEND")
    endif()

    # unusual os + arch warning
    if(NOT FFX_ARCH_NAME STREQUAL "arm")
		message(WARNING "The architecture of android is usually 'arm', while FFX_ARCH_NAME=${FFX_ARCH_NAME}")
	endif()
elseif(UNIX)
    set(LINUX TRUE)
    message("++ Building for Linux")
    add_definitions(-DFFX_PLATFORM_LINUX=1)
    if(NOT FFX_OS_NAME STREQUAL "linux")
        message(FATAL_ERROR "The targeted OS does not match FFX_API_BACKEND")
    endif()
else()
    message(FATAL_ERROR "Unknown or unsupported platform")
endif()

add_compile_definitions("$<$<CONFIG:Debug>:_DEBUG>")

get_property(_ffx_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(_ffx_multi_config AND NOT DEFINED FFX_DEBUG)
    # Do not cache an automatic value that would mask a later explicit override.
    message(STATUS "FFX_DEBUG follows the build configuration (ON for Debug)")
    add_compile_definitions("$<$<CONFIG:Debug>:FFX_DEBUG>")
else()
    set(FFX_DEBUG_DEFAULT OFF)
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        set(FFX_DEBUG_DEFAULT ON)
    endif()

    option(FFX_DEBUG "Enable FidelityFX debug code paths guarded by #ifdef FFX_DEBUG" ${FFX_DEBUG_DEFAULT})
    if(FFX_DEBUG)
        message(STATUS "FFX_DEBUG=ON (adding compile definition FFX_DEBUG)")
        add_compile_definitions(FFX_DEBUG)
    endif()
endif()

option(FFX_ENABLE_CPU_HEAP_TRACKING "Track CPU heap allocations owned by effect contexts" OFF)
if(FFX_ENABLE_CPU_HEAP_TRACKING)
    message(STATUS "FFX_ENABLE_CPU_HEAP_TRACKING=ON")
    add_compile_definitions(FFX_ENABLE_CPU_HEAP_TRACKING)
else()
    message(STATUS "FFX_ENABLE_CPU_HEAP_TRACKING=OFF")
endif()
if(FFX_FSR3_AS_LIBRARY)
    message(STATUS "Building FSR3 as a third-party library")
endif()

# The FFX_BUILD_AS_DLL will be used to control whether to build the sdk as a shared library.
# The FFX_BUILD_BACKEND_AS_DLL and FFX_BUILD_COMPONENT_AS_DLL control how the backend and components are linked.
if(NOT DEFINED FFX_BUILD_AS_DLL)
    set(FFX_BUILD_AS_DLL OFF)
endif()

if(NOT DEFINED FFX_BUILD_BACKEND_AS_DLL)
    set(FFX_BUILD_BACKEND_AS_DLL OFF)
endif()

if(NOT DEFINED FFX_BUILD_COMPONENT_AS_DLL)
    set(FFX_BUILD_COMPONENT_AS_DLL OFF)
endif()

if(NOT FFX_BUILD_AS_DLL)
    set(FFX_BUILD_BACKEND_AS_DLL OFF)
    set(FFX_BUILD_COMPONENT_AS_DLL OFF)
endif()

# Build the NG-feature Vulkan layer (VkLayer_arm_NG) alongside shared SDK builds by default.
# Do not cache an automatic value so toggling FFX_BUILD_AS_DLL in an existing build tree stays consistent.
if(NOT DEFINED FFX_BUILD_NGLAYER)
    set(FFX_BUILD_NGLAYER ${FFX_BUILD_AS_DLL})
endif()
if(FFX_BUILD_NGLAYER AND NOT FFX_BUILD_AS_DLL)
    message(FATAL_ERROR "FFX_BUILD_NGLAYER=ON requires a shared SDK build (FFX_BUILD_AS_DLL=ON).")
endif()

set(FFX_GLSL ON)
set(FFX_NSS ON)
set(FFX_FI ON)
set(FFX_OF ON)

include("${CMAKE_CURRENT_LIST_DIR}/sdk/cmake/optional_shader_stages.cmake")

option(UNIT_TEST "Build unit tests." OFF)
option(FFX_CAPTURE_ENABLED "Enable runtime capture integration" ON)
option(FFX_ENABLE_SPDLOG "Enable the SDK's bundled local logging sink" ON)
message(STATUS "NSS_ENABLE_DEBUG_VIEW=${NSS_ENABLE_DEBUG_VIEW}")
message(STATUS "FRAMEINTERPOLATION_ENABLE_DEBUG_VIEW=${FRAMEINTERPOLATION_ENABLE_DEBUG_VIEW}")

include("${CMAKE_CURRENT_SOURCE_DIR}/sdk/cmake/ffx_output_root.cmake")
ffx_set_output_root("${CMAKE_HOME_DIRECTORY}")

# Select ARM-enabled headers before any Vulkan imported targets are created.
set(Vulkan_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/sdk/include/vulkan-headers")

if(UNIT_TEST)
    add_subdirectory(unit_test)
endif()

add_subdirectory(./ffx-api)

option(FFX_BUILD_SAMPLES "Build the Sample code (samples/)" OFF)
if(FFX_BUILD_SAMPLES)
    enable_testing()
    add_subdirectory(samples)
endif()

# Build the NG-feature Vulkan layer (VkLayer_arm_NG) alongside shared SDK builds.
if(FFX_BUILD_NGLAYER)
    add_subdirectory(layer)
    if(TARGET sdk_unit_test AND FFX_BUILD_AS_DLL)
        target_compile_definitions(sdk_unit_test PRIVATE NGSDK_TEST_LAYER_MODULE="$<TARGET_FILE:NGLayer>")
        add_dependencies(sdk_unit_test NGLayer)
        target_link_libraries(sdk_unit_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
endif()
