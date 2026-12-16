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

if(NOT ${FFX_API_VK})
    return()
endif()

message(STATUS "Configure sdk/src/backends/vk")
message(STATUS "FFX_BUILD_BACKEND_AS_DLL =${FFX_BUILD_BACKEND_AS_DLL}")

# Avoid MSBuild's ParallelCustomBuild batch failures during Vulkan shader generation.
if(POLICY CMP0147)
    cmake_policy(SET CMP0147 OLD)
endif()

#include CMake custom command generator functions for compiling shaders.
include("${FFX_GPU_PATH}/CMakeCompileShaders.txt")

function (CheckVulkanSDKVersion)
    # set the desired version
    set(vulkan_min_version "1.3.250")
    message(STATUS "Vulkan_VERSION=${Vulkan_VERSION}")

    if (Vulkan_VERSION VERSION_LESS ${vulkan_min_version})
        message(WARNING "Vulkan SDK ${vulkan_min_version} or above is required. Found Vulkan SDK ${Vulkan_VERSION}")
    endif()
endfunction()

find_package(Vulkan REQUIRED)
find_package(Threads REQUIRED)

message(STATUS "Vulkan_INCLUDE_DIR=${Vulkan_INCLUDE_DIR}")
message(STATUS "Vulkan_INCLUDE_DIRS=${Vulkan_INCLUDE_DIRS}")

CheckVulkanSDKVersion()

set(PUBLIC_SHADERS "")
set(PRIVATE_SHADERS "")

file(GLOB PRIVATE_SOURCE
    "${FFX_SHARED_PATH}/ffx_assert.cpp"
    "${FFX_SHARED_PATH}/ffx_util.cpp"
	"${FFX_SRC_BACKENDS_PATH}/shared/*.h"
	"${FFX_SRC_BACKENDS_PATH}/shared/*.cpp"
	"${FFX_SRC_BACKENDS_PATH}/shared/blob_accessors/"
	"${FFX_SRC_BACKENDS_PATH}/shared/blob_accessors/"
    "${CMAKE_CURRENT_SOURCE_DIR}/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp"
)

if (FFX_FI OR FFX_ALL)
	#if(WIN32)
		file(GLOB FRAME_INTERPOLATION_SWAPCHAIN_SRC
			"${CMAKE_CURRENT_SOURCE_DIR}/FrameInterpolationSwapchain/*.h"
			"${CMAKE_CURRENT_SOURCE_DIR}/FrameInterpolationSwapchain/*.cpp"
		)
		list(APPEND PRIVATE_SOURCE ${FRAME_INTERPOLATION_SWAPCHAIN_SRC})
	#endif()
endif()

if (FFX_FI OR FFX_ALL)
	set(FFX_FI_PRIVATE_SOURCE
		"${FFX_SRC_BACKENDS_PATH}/shared/blob_accessors/ffx_frameinterpolation_shaderblobs.h"
		"${FFX_SRC_BACKENDS_PATH}/shared/blob_accessors/ffx_frameinterpolation_shaderblobs.cpp")
	list(APPEND PRIVATE_SOURCE ${FFX_FI_PRIVATE_SOURCE})

	# Add shaders for Frame Interpolation

	file(GLOB FFX_FI_PRIVATE_SHADERS
		"${CMAKE_CURRENT_SOURCE_DIR}/shaders/frameinterpolation/*.glsl")
	list(APPEND PRIVATE_SHADERS ${FFX_FI_PRIVATE_SHADERS})

	file(GLOB FFX_FI_PUBLIC_SHADERS
		"${FFX_GPU_PATH}/frameinterpolation/*.h"
		"${FFX_GPU_PATH}/frameinterpolation/*.glsl")
	list(APPEND PUBLIC_SHADERS ${FFX_FI_PUBLIC_SHADERS})
endif()

if (FFX_NSS OR FFX_ALL)
	set(FFX_NSS_PRIVATE_SOURCE
		"${FFX_SRC_BACKENDS_PATH}/shared/blob_accessors/ffx_nss_shaderblobs.h"
		"${FFX_SRC_BACKENDS_PATH}/shared/blob_accessors/ffx_nss_shaderblobs.cpp")
	list(APPEND PRIVATE_SOURCE ${FFX_NSS_PRIVATE_SOURCE})
	
	# Add shaders for nss
	
	file(GLOB FFX_NSS_PRIVATE_SHADERS
		"${CMAKE_CURRENT_SOURCE_DIR}/shaders/nss/*.glsl")
	list(APPEND PRIVATE_SHADERS ${FFX_NSS_PRIVATE_SHADERS})
	
	file(GLOB FFX_NSS_PUBLIC_SHADERS
		"${FFX_GPU_PATH}/nss/*.h"
		"${FFX_GPU_PATH}/nss/*.glsl")
	list(APPEND PUBLIC_SHADERS ${FFX_NSS_PUBLIC_SHADERS})
endif()


if (FFX_OF OR FFX_ALL)
	set(ARM_OF_PRIVATE_SOURCE
		"${FFX_SRC_BACKENDS_PATH}/shared/blob_accessors/ffx_opticalflow_shaderblobs.h"
		"${FFX_SRC_BACKENDS_PATH}/shared/blob_accessors/ffx_opticalflow_shaderblobs.cpp")
	list(APPEND PRIVATE_SOURCE ${ARM_OF_PRIVATE_SOURCE})

	# Add shaders for Arm Optical Flow

	file(GLOB ARM_OF_PRIVATE_SHADERS
		"${CMAKE_CURRENT_SOURCE_DIR}/shaders/opticalflow/*.glsl"
		"${CMAKE_CURRENT_SOURCE_DIR}/shaders/opticalflow/*.comp"
		"${CMAKE_CURRENT_SOURCE_DIR}/shaders/opticalflow/*.frag"
		"${CMAKE_CURRENT_SOURCE_DIR}/shaders/opticalflow/*.vert")
	list(APPEND PRIVATE_SHADERS ${ARM_OF_PRIVATE_SHADERS})

	file(GLOB ARM_OF_PUBLIC_SHADERS
		"${FFX_GPU_PATH}/opticalflow/*.h"
		"${FFX_GPU_PATH}/opticalflow/*.glsl")
	list(APPEND PUBLIC_SHADERS ${ARM_OF_PUBLIC_SHADERS})
endif()

file(GLOB_RECURSE PUBLIC_SOURCE
    "${FFX_HOST_BACKENDS_PATH}/vk/*.h")

if (FFX_BUILD_BACKEND_AS_DLL)
    add_library(ffx_backend_vk_${FFX_PLATFORM_NAME} SHARED ${PRIVATE_SOURCE} ${PUBLIC_SOURCE} ${PRIVATE_SHADERS} ${PUBLIC_SHADERS})
    target_compile_definitions(ffx_backend_vk_${FFX_PLATFORM_NAME} PUBLIC NGFI_BACKEND_SHARED PRIVATE NGFI_BACKEND_EXPORTS)
else()
    add_library(ffx_backend_vk_${FFX_PLATFORM_NAME} STATIC ${PRIVATE_SOURCE} ${PUBLIC_SOURCE} ${PRIVATE_SHADERS} ${PUBLIC_SHADERS})
endif()

# Frame pacing owns its runtime and platform dependencies, including when built shared.
if(FFX_FI OR FFX_ALL)
    if(NOT TARGET ng_runtime)
        add_subdirectory("${FFX_SHARED_PATH}/runtime" "${CMAKE_CURRENT_BINARY_DIR}/ng_runtime")
    endif()
    find_package(Threads REQUIRED)
    target_link_libraries(ffx_backend_vk_${FFX_PLATFORM_NAME} PRIVATE ng_runtime Threads::Threads ${CMAKE_DL_LIBS})
endif()

# Link against SPIRV-Tools built from source
target_link_libraries(ffx_backend_vk_${FFX_PLATFORM_NAME} PRIVATE SPIRV-Tools-opt)
target_link_libraries(ffx_backend_vk_${FFX_PLATFORM_NAME} PRIVATE SPIRV-Tools)
target_link_libraries(ffx_backend_vk_${FFX_PLATFORM_NAME} PRIVATE ffx_logging)
target_link_libraries(ffx_backend_vk_${FFX_PLATFORM_NAME} PRIVATE Threads::Threads)

# Include SPIRV-Tools headers
target_include_directories(ffx_backend_vk_${FFX_PLATFORM_NAME} PRIVATE
    "${FFX_LIB_PATH}/SPIRV-Tools/include"
    "${FFX_LIB_PATH}/SPIRV-Headers/include"
)

# Depend on vulkan-headers in the sdk/include folder to ensure that the Vulkan headers are available.
target_include_directories(ffx_backend_vk_${FFX_PLATFORM_NAME} PUBLIC "${Vulkan_INCLUDE_DIR}")

# vk backend source
source_group("private_source"  FILES ${PRIVATE_SOURCE})
source_group("public_source"   FILES ${PUBLIC_SOURCE})
source_group("private_shaders" FILES ${PRIVATE_SHADERS})
source_group("public_shaders"  FILES ${PUBLIC_SHADERS})

# --- Portable, short per-config output dir for generated FidelityFX headers ---
get_property(_ffx_backend_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(_ffx_backend_multi_config)
  get_filename_component(_ffx_build_tree_name "${CMAKE_BINARY_DIR}" NAME)
  set(_ffx_config_subdir "$<CONFIG>/")
  if(_ffx_build_tree_name IN_LIST CMAKE_CONFIGURATION_TYPES)
    set(_ffx_config_subdir "$<$<NOT:$<CONFIG:${_ffx_build_tree_name}>>:$<CONFIG>/>")
  endif()

  set(FFX_PASS_SHADER_OUTPUT_PATH
      "${CMAKE_BINARY_DIR}/${_ffx_config_subdir}ffx_shaders"
      CACHE PATH "" FORCE)
  set(FFX_PASS_DATA_GRAPH_OUTPUT_PATH
      "${CMAKE_BINARY_DIR}/${_ffx_config_subdir}ffx_graphs"
      CACHE PATH "" FORCE)
else()
  # Single-config generators (Ninja/Make — Android uses Ninja)
  set(FFX_PASS_SHADER_OUTPUT_PATH
      "${CMAKE_BINARY_DIR}/ffx_shaders"
      CACHE PATH "" FORCE)
  set(FFX_PASS_DATA_GRAPH_OUTPUT_PATH
      "${CMAKE_BINARY_DIR}/ffx_graphs"
      CACHE PATH "" FORCE)

  file(MAKE_DIRECTORY "${FFX_PASS_SHADER_OUTPUT_PATH}")
  file(MAKE_DIRECTORY "${FFX_PASS_DATA_GRAPH_OUTPUT_PATH}")
endif()

target_include_directories(ffx_backend_vk_${FFX_PLATFORM_NAME} PUBLIC ${FFX_INCLUDE_PATH})
target_include_directories(ffx_backend_vk_${FFX_PLATFORM_NAME} PUBLIC ${FFX_LIB_PATH})
target_include_directories(ffx_backend_vk_${FFX_PLATFORM_NAME} PUBLIC ${FFX_PASS_SHADER_OUTPUT_PATH})
target_include_directories(ffx_backend_vk_${FFX_PLATFORM_NAME} PUBLIC ${FFX_PASS_DATA_GRAPH_OUTPUT_PATH})
target_include_directories(ffx_backend_vk_${FFX_PLATFORM_NAME} PRIVATE ${FFX_COMPONENTS_PATH})
target_include_directories(ffx_backend_vk_${FFX_PLATFORM_NAME} PRIVATE ${FFX_SHARED_PATH})
target_include_directories(ffx_backend_vk_${FFX_PLATFORM_NAME} PRIVATE "${FFX_SRC_BACKENDS_PATH}/shared")
target_include_directories(ffx_backend_vk_${FFX_PLATFORM_NAME} PRIVATE ${FFX_PASS_SHADER_OUTPUT_PATH})
target_include_directories(ffx_backend_vk_${FFX_PLATFORM_NAME} PRIVATE ${FFX_PASS_DATA_GRAPH_OUTPUT_PATH})

set_source_files_properties(${PRIVATE_SHADERS} PROPERTIES HEADER_FILE_ONLY TRUE)
set_source_files_properties(${PUBLIC_SHADERS} PROPERTIES HEADER_FILE_ONLY TRUE)

if (FFX_AUTO_COMPILE_SHADERS)
    set(FFX_SC_DEPENDENT_TARGET ffx_backend_vk_${FFX_PLATFORM_NAME})
else()
    set(FFX_SC_DEPENDENT_TARGET ffx_backend_vk_shaders_${FFX_PLATFORM_NAME})
    add_custom_target(${FFX_SC_DEPENDENT_TARGET})
    #add_dependencies(ffx_backend_vk_${FFX_PLATFORM_NAME} ${FFX_SC_DEPENDENT_TARGET})
endif()

if(${CMAKE_VERSION} VERSION_GREATER_EQUAL "3.20.0")
	cmake_policy(SET CMP0116 OLD)
endif()

if (FFX_FI OR FFX_ALL)
	target_compile_definitions(ffx_backend_vk_${FFX_PLATFORM_NAME} PRIVATE
		FFX_FI
		${FFX_FI_SHADER_STAGE_DEFINITIONS})
	include (CMakeShadersArmFrameinterpolation.txt)
endif()


if (FFX_OF OR FFX_ALL)
	target_compile_definitions(ffx_backend_vk_${FFX_PLATFORM_NAME} PRIVATE FFX_OF ${FFX_OF_SHADER_STAGE_DEFINITIONS})
	include (CMakeShadersOpticalflow.txt)
endif()

if (FFX_NSS OR FFX_ALL)
	target_compile_definitions(ffx_backend_vk_${FFX_PLATFORM_NAME} PRIVATE
		FFX_NSS
		${FFX_NSS_SHADER_STAGE_DEFINITIONS})
	include (CMakeShadersNSS.txt)
endif()

add_custom_target(ffx_shader_permutations_vk DEPENDS ${FFX_SC_PERMUTATION_OUTPUTS})
add_dependencies(${FFX_SC_DEPENDENT_TARGET} ffx_shader_permutations_vk)

# Make sure shader builds are a dependency of the backend
add_dependencies(ffx_backend_vk_${FFX_PLATFORM_NAME} ffx_shader_permutations_vk)

# Add to solution folder.
set_target_properties(ffx_backend_vk_${FFX_PLATFORM_NAME} PROPERTIES FOLDER Backends)
set_target_properties(ffx_shader_permutations_vk PROPERTIES FOLDER Backends)
