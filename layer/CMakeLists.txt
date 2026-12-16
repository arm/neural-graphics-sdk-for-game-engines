# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.23)
project(NGLayer LANGUAGES CXX)

include("${CMAKE_CURRENT_SOURCE_DIR}/../sdk/cmake/release_build.cmake")

# Canonical short name for the layer. The Vulkan layer name is derived from
# this via "VK_LAYER_ARM_<name>"; platform-specific binary/manifest filenames
# keep Linux and Android layer libraries from colliding in release packages.
set(NGLAYER_SHORT_NAME      "NG")
set(NGLAYER_NAME            "VK_LAYER_ARM_${NGLAYER_SHORT_NAME}")
set(NGLAYER_OUTPUT_NAME     "VkLayer_arm_${NGLAYER_SHORT_NAME}")
set(NGLAYER_MANIFEST_LINUX   "VkLayer_arm_${NGLAYER_SHORT_NAME}_linux.json")
set(NGLAYER_MANIFEST_ANDROID "VkLayer_arm_${NGLAYER_SHORT_NAME}_android.json")
set(NGLAYER_MANIFEST_WINDOWS "VkLayer_arm_${NGLAYER_SHORT_NAME}_windows.json")

if(ANDROID)
    set(NGLAYER_OUTPUT_NAME "VkLayer_arm_${NGLAYER_SHORT_NAME}_android")
elseif(WIN32)
    set(NGLAYER_OUTPUT_NAME "VkLayer_arm_${NGLAYER_SHORT_NAME}_windows")
elseif(UNIX)
    set(NGLAYER_OUTPUT_NAME "VkLayer_arm_${NGLAYER_SHORT_NAME}_linux")
endif()

set(FFVK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../sdk/src/backends/vk")
set(FISDK_DIR "${FFVK_DIR}/FrameInterpolationSwapchain")

# The layer is also configured directly by the Android project build script.
# In that mode the SDK root has not created the shared logging target yet.
if(NOT TARGET ffx_logging)
    option(FFX_ENABLE_SPDLOG "Enable the SDK's bundled local logging sink" ON)
    add_subdirectory(
        "${CMAKE_CURRENT_SOURCE_DIR}/../sdk/third_party"
        "${CMAKE_CURRENT_BINARY_DIR}/ffx_third_party")
    add_library(ffx_logging STATIC
        "${CMAKE_CURRENT_SOURCE_DIR}/../sdk/src/shared/ffx_logging.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/../sdk/src/shared/ffx_logging.h")
    target_include_directories(ffx_logging PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/../sdk/src/shared"
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../sdk/include")
    target_compile_features(ffx_logging PRIVATE cxx_std_17)
    target_compile_definitions(ffx_logging PRIVATE FFX_ENABLE_SPDLOG=$<BOOL:${FFX_ENABLE_SPDLOG}>)
    if(FFX_ENABLE_SPDLOG)
        target_link_libraries(ffx_logging PRIVATE ffx::spdlog)
    endif()
    if(MSVC)
        target_compile_options(ffx_logging PRIVATE /EHs-c-)
        target_compile_definitions(ffx_logging PRIVATE _HAS_EXCEPTIONS=0)
    else()
        target_compile_options(ffx_logging PRIVATE -fno-exceptions)
    endif()
    set_target_properties(ffx_logging PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

add_library(NGLayer SHARED
    NGLayer.cpp
)

if(NOT (DEFINED SDK_LIB_NAME AND TARGET "${SDK_LIB_NAME}"))
    if(ANDROID)
        set(_nglayer_sdk_name ngsdk_android_arm)
    elseif(WIN32)
        set(_nglayer_sdk_name ngsdk_windows_x64)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
        set(_nglayer_sdk_name ngsdk_linux_arm)
    else()
        set(_nglayer_sdk_name ngsdk_linux_x64)
    endif()
    set(NGLAYER_SDK_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../bin" CACHE PATH "Directory containing the matching shared SDK runtime")
    add_library(nglayer_sdk_runtime SHARED IMPORTED)
    if(WIN32)
        set_target_properties(nglayer_sdk_runtime PROPERTIES
            IMPORTED_IMPLIB "${NGLAYER_SDK_DIRECTORY}/${_nglayer_sdk_name}.lib"
            IMPORTED_LOCATION "${NGLAYER_SDK_DIRECTORY}/${_nglayer_sdk_name}.dll")
    else()
        set_target_properties(nglayer_sdk_runtime PROPERTIES
            IMPORTED_LOCATION "${NGLAYER_SDK_DIRECTORY}/lib${_nglayer_sdk_name}.so")
    endif()
    target_link_libraries(NGLayer PRIVATE nglayer_sdk_runtime)
else()
    target_link_libraries(NGLayer PRIVATE ${SDK_LIB_NAME})
endif()

if(NOT TARGET ng_runtime)
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../sdk/src/shared/runtime" "${CMAKE_CURRENT_BINARY_DIR}/ng_runtime")
endif()
find_package(Threads REQUIRED)
target_link_libraries(NGLayer PRIVATE ng_runtime Threads::Threads ${CMAKE_DL_LIBS})

if(NOT NGLAYER_VULKAN_INCLUDE_DIR)
    set(NGLAYER_VULKAN_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../sdk/include/vulkan-headers")
endif()
if(NOT EXISTS "${NGLAYER_VULKAN_INCLUDE_DIR}/vulkan/vk_layer.h")
    message(FATAL_ERROR "NGLayer: Vulkan headers not found at '${NGLAYER_VULKAN_INCLUDE_DIR}/vulkan'. Pass -DNGLAYER_VULKAN_INCLUDE_DIR=<path>.")
endif()

# FidelityFX SDK headers needed by the private runtime interface.
set(FFSDK_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/../sdk/include")

# Prefer this SDK's headers over parent-project dependency copies.
target_include_directories(NGLayer BEFORE PRIVATE "${FFSDK_INCLUDE}")
target_include_directories(NGLayer PRIVATE
    "${NGLAYER_VULKAN_INCLUDE_DIR}"
    "${FISDK_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${FFVK_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../sdk/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/../sdk/src/shared"
    "${CMAKE_CURRENT_SOURCE_DIR}/../sdk/src/backends/shared"
    "${CMAKE_CURRENT_SOURCE_DIR}/../sdk/libs/SPIRV-Tools/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../sdk/libs/SPIRV-Headers/include"
)
target_compile_features(NGLayer PRIVATE cxx_std_17)
target_link_libraries(NGLayer PRIVATE ffx_logging)
target_compile_definitions(NGLayer PRIVATE
    # Enable the platform-specific FFX_API export annotation for runtime symbol lookup
    # (__declspec(dllexport) on Windows, default visibility on supported non-Windows builds).
    FFX_BUILD_AS_DLL
)

function(nglayer_configure_platform target)
    if(WIN32)
        target_compile_definitions(${target} PRIVATE FFX_PLATFORM_WINDOWS=1)
    elseif(ANDROID)
        target_compile_definitions(${target} PRIVATE FFX_PLATFORM_ANDROID=1)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_compile_definitions(${target} PRIVATE FFX_PLATFORM_LINUX=1)
    else()
        message(FATAL_ERROR "NGLayer supports Windows, Android and Linux build targets only.")
    endif()
endfunction()

nglayer_configure_platform(NGLayer)

if(MSVC)
    target_compile_options(NGLayer PRIVATE /W3)
else()
    target_compile_options(NGLayer PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

set_target_properties(NGLayer PROPERTIES OUTPUT_NAME "${NGLAYER_OUTPUT_NAME}")

if(ANDROID)
    target_link_options(NGLayer PRIVATE
        LINKER:-z,max-page-size=16384
        LINKER:-z,common-page-size=16384
    )
    target_link_libraries(NGLayer PRIVATE android atomic)
endif()

# --- Output placement ------------------------------------------------------
# When built as part of NG-SDK (FFX_BUILD_NGLAYER defined) or when
# FFX_OUTPUT_ROOT is explicitly provided, place the produced shared library
# and manifest in ${FFX_OUTPUT_ROOT} (defaulting to ${CMAKE_HOME_DIRECTORY}/bin
# in top-level SDK builds).
#
# When built standalone without FFX_OUTPUT_ROOT, leave the artifact in the
# default CMake output location.
if(DEFINED FFX_BUILD_NGLAYER OR DEFINED FFX_OUTPUT_ROOT)
    include("${CMAKE_CURRENT_SOURCE_DIR}/../sdk/cmake/ffx_output_root.cmake")
    ffx_set_output_root("${CMAKE_HOME_DIRECTORY}")

    set_target_properties(NGLayer PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY               "${FFX_OUTPUT_ROOT}"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG         "${FFX_OUTPUT_ROOT}"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE       "${FFX_OUTPUT_ROOT}"
        RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${FFX_OUTPUT_ROOT}"
        RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL    "${FFX_OUTPUT_ROOT}"
        LIBRARY_OUTPUT_DIRECTORY               "${FFX_OUTPUT_ROOT}"
        LIBRARY_OUTPUT_DIRECTORY_DEBUG         "${FFX_OUTPUT_ROOT}"
        LIBRARY_OUTPUT_DIRECTORY_RELEASE       "${FFX_OUTPUT_ROOT}"
        LIBRARY_OUTPUT_DIRECTORY_RELWITHDEBINFO "${FFX_OUTPUT_ROOT}"
        LIBRARY_OUTPUT_DIRECTORY_MINSIZEREL    "${FFX_OUTPUT_ROOT}"
        ARCHIVE_OUTPUT_DIRECTORY               "${FFX_OUTPUT_ROOT}"
        ARCHIVE_OUTPUT_DIRECTORY_DEBUG         "${FFX_OUTPUT_ROOT}"
        ARCHIVE_OUTPUT_DIRECTORY_RELEASE       "${FFX_OUTPUT_ROOT}"
        ARCHIVE_OUTPUT_DIRECTORY_RELWITHDEBINFO "${FFX_OUTPUT_ROOT}"
        ARCHIVE_OUTPUT_DIRECTORY_MINSIZEREL    "${FFX_OUTPUT_ROOT}"
    )

    # Copy the platform-appropriate manifest into ${FFX_OUTPUT_ROOT}
    # alongside the freshly built layer so that consumers picking up the output
    # snapshot get a self-contained Vulkan layer drop.
    if(ANDROID)
        set(_nglayer_manifest "${CMAKE_CURRENT_SOURCE_DIR}/${NGLAYER_MANIFEST_ANDROID}")
        set(_nglayer_manifest_output "${FFX_OUTPUT_ROOT}/${NGLAYER_MANIFEST_ANDROID}")
    elseif(WIN32)
        set(_nglayer_manifest "${CMAKE_CURRENT_SOURCE_DIR}/${NGLAYER_MANIFEST_WINDOWS}")
        set(_nglayer_manifest_output "${FFX_OUTPUT_ROOT}/${NGLAYER_MANIFEST_WINDOWS}")
    else()
        set(_nglayer_manifest "${CMAKE_CURRENT_SOURCE_DIR}/${NGLAYER_MANIFEST_LINUX}")
        set(_nglayer_manifest_output "${FFX_OUTPUT_ROOT}/${NGLAYER_MANIFEST_LINUX}")
    endif()
    add_custom_command(TARGET NGLayer POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_nglayer_manifest}"
                "${_nglayer_manifest_output}"
        COMMENT "NGLayer: staging Vulkan layer manifest into ${FFX_OUTPUT_ROOT}"
        VERBATIM
    )
endif()
