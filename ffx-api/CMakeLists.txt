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
message(STATUS "Start configure ffx-api")
message(STATUS "FFX_API_BACKEND=${FFX_API_BACKEND}")

if(POLICY CMP0147)
	# parallel custom command builds (used for shader compilation)
	cmake_policy(SET CMP0147 NEW)
endif()

project(FFX_API_${FFX_API_BACKEND})

include("${CMAKE_CURRENT_LIST_DIR}/../sdk/cmake/optional_shader_stages.cmake")

set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if (MSVC)
    set(CMAKE_CXX_FLAGS  "${CMAKE_CXX_FLAGS} /W3")
endif()

if(NOT FFX_FSR3_AS_LIBRARY)
	include("${CMAKE_CURRENT_SOURCE_DIR}/../sdk/cmake/ffx_output_root.cmake")
	ffx_set_output_root("${CMAKE_HOME_DIRECTORY}")
	set(CMAKE_CONFIGURATION_TYPES Debug Release RelWithDebInfo)
	set(CMAKE_DEBUG_POSTFIX d)
	set(CMAKE_RELWITHDEBINFO_POSTFIX drel)

	set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${FFX_OUTPUT_ROOT})
	set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG ${FFX_OUTPUT_ROOT})
	set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE ${FFX_OUTPUT_ROOT})
	set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${FFX_OUTPUT_ROOT})
	set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL ${FFX_OUTPUT_ROOT})
	set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${FFX_OUTPUT_ROOT})
	set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY_DEBUG ${FFX_OUTPUT_ROOT})
	set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY_RELEASE ${FFX_OUTPUT_ROOT})
	set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY_RELWITHDEBINFO ${FFX_OUTPUT_ROOT})
	set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY_MINSIZEREL ${FFX_OUTPUT_ROOT})
	set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${FFX_OUTPUT_ROOT})
	set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_DEBUG ${FFX_OUTPUT_ROOT})
	set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_RELEASE ${FFX_OUTPUT_ROOT})
	set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_RELWITHDEBINFO ${FFX_OUTPUT_ROOT})
	set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_MINSIZEREL ${FFX_OUTPUT_ROOT})
endif()

add_compile_definitions(FFXDLL_VERSION_MAJOR=1)
add_compile_definitions(FFXDLL_VERSION_MINOR=1)
add_compile_definitions(FFXDLL_VERSION_PATCH=1)

if (DEFINED ENV{CI_PIPELINE_ID})
add_compile_definitions(CI_PIPELINE_ID=$ENV{CI_PIPELINE_ID})
else()
add_compile_definitions(CI_PIPELINE_ID=0)
endif()

file(GLOB private_ffx_api
	${CMAKE_CURRENT_SOURCE_DIR}/src/resource/*.*
	${CMAKE_CURRENT_SOURCE_DIR}/src/backends.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/backends.h
	${CMAKE_CURRENT_SOURCE_DIR}/src/ffx_api.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/ffx_provider_external.h
	${CMAKE_CURRENT_SOURCE_DIR}/src/ffx_provider.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/ffx_provider.h
	${CMAKE_CURRENT_SOURCE_DIR}/src/validation.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/validation.h
	)

if(FFX_CAPTURE_ENABLED)
	set(private_ffx_api_capture
		${CMAKE_CURRENT_SOURCE_DIR}/src/capture/common.h
		${CMAKE_CURRENT_SOURCE_DIR}/src/capture/common.cpp
		${CMAKE_CURRENT_SOURCE_DIR}/src/capture/base.h
		${CMAKE_CURRENT_SOURCE_DIR}/src/capture/base.cpp)
endif()

if (FFX_FI OR FFX_ALL)
	set(private_ffx_api_framegeneration
		${CMAKE_CURRENT_SOURCE_DIR}/src/ffx_provider_framegeneration.h
		${CMAKE_CURRENT_SOURCE_DIR}/src/ffx_provider_framegeneration.cpp
		${CMAKE_CURRENT_SOURCE_DIR}/src/ffx_provider_framegeneration_diagnostics.h
		${CMAKE_CURRENT_SOURCE_DIR}/src/ffx_provider_framegeneration_diagnostics.cpp)
	if(FFX_CAPTURE_ENABLED)
		list(APPEND private_ffx_api_capture
			${CMAKE_CURRENT_SOURCE_DIR}/src/capture/framegenerations.h
			${CMAKE_CURRENT_SOURCE_DIR}/src/capture/framegenerations.cpp)
	endif()
	list(APPEND private_ffx_api ${private_ffx_api_framegeneration})
endif()

if(FFX_NSS OR FFX_ALL)
	set(private_ffx_api_nss
		${CMAKE_CURRENT_SOURCE_DIR}/src/ffx_provider_nss.h
		${CMAKE_CURRENT_SOURCE_DIR}/src/ffx_provider_nss.cpp)
	if(FFX_CAPTURE_ENABLED)
		list(APPEND private_ffx_api_capture
			${CMAKE_CURRENT_SOURCE_DIR}/src/capture/neuralssuperresolution.h
			${CMAKE_CURRENT_SOURCE_DIR}/src/capture/neuralssuperresolution.cpp)
	endif()
	list(APPEND private_ffx_api ${private_ffx_api_nss})
endif()

if(FFX_CAPTURE_ENABLED)
	list(APPEND private_ffx_api ${private_ffx_api_capture})
	if(UNIT_TEST AND FFX_BUILD_AS_DLL)
		# Capture tests need private provider helpers that are not shared-library exports.
		target_sources(sdk_unit_test PRIVATE ${private_ffx_api_capture})
	endif()
endif()

file(GLOB public_ffx_api
	${CMAKE_CURRENT_SOURCE_DIR}/include/ffx_api/*.h
	${CMAKE_CURRENT_SOURCE_DIR}/include/ffx_api/*.hpp)

if (FFX_GRAPHICS_API STREQUAL vk)
	message(STATUS "Setting FFX_BACKEND_VK")
	add_compile_definitions(FFXDLL_VERSION_API=VK)
	set_property(DIRECTORY APPEND PROPERTY COMPILE_DEFINITIONS FFX_BACKEND_VK)

	if (FFX_FI OR FFX_ALL)
		file(GLOB private_ffx_api_backend_vk
			${CMAKE_CURRENT_SOURCE_DIR}/src/vk/*.h
			${CMAKE_CURRENT_SOURCE_DIR}/src/vk/*.cpp)
	endif()

	file(GLOB public_ffx_api_backend_vk
		${CMAKE_CURRENT_SOURCE_DIR}/include/ffx_api/vk/*.h
		${CMAKE_CURRENT_SOURCE_DIR}/include/ffx_api/vk/*.hpp)
endif()

# Use operating system and architecture as the postfix for the library name
# We might consider add graphics api when we start supporting other than vulkan(for example dx12)
if(FFX_BUILD_AS_DLL)
	add_library(${SDK_LIB_NAME} SHARED ${private_ffx_api} ${private_ffx_api_backend_vk} ${public_ffx_api} ${public_ffx_api_backend_vk})
	# Only check OS name for android.
	if(FFX_OS_NAME STREQUAL "android")
		set_target_properties(${SDK_LIB_NAME} PROPERTIES
			OUTPUT_NAME "${SDK_LIB_NAME}"
			DEBUG_POSTFIX ""
			RELWITHDEBINFO_POSTFIX ""
			LIBRARY_OUTPUT_DIRECTORY "${FFX_OUTPUT_ROOT}"
			LIBRARY_OUTPUT_DIRECTORY_DEBUG "${FFX_OUTPUT_ROOT}"
			LIBRARY_OUTPUT_DIRECTORY_RELEASE "${FFX_OUTPUT_ROOT}"
			LIBRARY_OUTPUT_DIRECTORY_RELWITHDEBINFO "${FFX_OUTPUT_ROOT}"
			LIBRARY_OUTPUT_DIRECTORY_MINSIZEREL "${FFX_OUTPUT_ROOT}"
			RUNTIME_OUTPUT_DIRECTORY "${FFX_OUTPUT_ROOT}"
			RUNTIME_OUTPUT_DIRECTORY_DEBUG "${FFX_OUTPUT_ROOT}"
			RUNTIME_OUTPUT_DIRECTORY_RELEASE "${FFX_OUTPUT_ROOT}"
			RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${FFX_OUTPUT_ROOT}"
			RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${FFX_OUTPUT_ROOT}"
			ARCHIVE_OUTPUT_DIRECTORY "${FFX_OUTPUT_ROOT}"
			ARCHIVE_OUTPUT_DIRECTORY_DEBUG "${FFX_OUTPUT_ROOT}"
			ARCHIVE_OUTPUT_DIRECTORY_RELEASE "${FFX_OUTPUT_ROOT}"
			ARCHIVE_OUTPUT_DIRECTORY_RELWITHDEBINFO "${FFX_OUTPUT_ROOT}"
			ARCHIVE_OUTPUT_DIRECTORY_MINSIZEREL "${FFX_OUTPUT_ROOT}"
			LINK_FLAGS "-Wl,-soname,lib${SDK_LIB_NAME}.so"
		)
	endif()

	if(WIN32)
		set_target_properties(${SDK_LIB_NAME} PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS OFF)
	endif()

	# For android we use 16kb alignment as default.
	if(FFX_OS_NAME STREQUAL "android")
		target_link_options(
				${SDK_LIB_NAME}
				PRIVATE
				LINKER:-z,max-page-size=16384
				LINKER:-z,common-page-size=16384
		)
	endif()
else()
	add_library(${SDK_LIB_NAME} STATIC ${private_ffx_api} ${private_ffx_api_backend_vk} ${public_ffx_api} ${public_ffx_api_backend_vk})
endif()

if(FFX_CAPTURE_ENABLED AND NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
	set(_capture_visibility_targets ${SDK_LIB_NAME})
	if(UNIT_TEST AND FFX_BUILD_AS_DLL AND TARGET sdk_unit_test)
		list(APPEND _capture_visibility_targets sdk_unit_test)
	endif()
	set_source_files_properties(${private_ffx_api_capture}
		TARGET_DIRECTORY ${_capture_visibility_targets}
		PROPERTIES COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
	unset(_capture_visibility_targets)
endif()

option(FFXAPI_VALIDATION "Enable public API extension diagnostics" OFF)
if(FFXAPI_VALIDATION)
	target_compile_definitions(${SDK_LIB_NAME} PRIVATE FFXAPI_VALIDATION)
endif()

source_group("private_source" FILES ${private_ffx_api})
source_group("public_source"  FILES ${public_ffx_api})

if (FFX_GRAPHICS_API STREQUAL "vk")
	source_group("private_source\\vk" FILES ${private_ffx_api_backend_vk})
	source_group("public_source\\vk"  FILES ${public_ffx_api_backend_vk})
endif()

target_include_directories(${SDK_LIB_NAME} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(${SDK_LIB_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_include_directories(${SDK_LIB_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../sdk/include)
target_include_directories(${SDK_LIB_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../sdk/src)
target_include_directories(${SDK_LIB_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../sdk/src/shared)
target_include_directories(${SDK_LIB_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../sdk/src/shared/runtime)
target_compile_definitions(${SDK_LIB_NAME} PRIVATE NGFI_RUNTIME_EXPORTS)
target_include_directories(${SDK_LIB_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../sdk/src/components/frameinterpolation)
target_include_directories(${SDK_LIB_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../sdk/src/components/opticalflow)
target_compile_definitions(${SDK_LIB_NAME}
    PRIVATE
        FFX_CAPTURE_ENABLED=$<BOOL:${FFX_CAPTURE_ENABLED}>
        $<$<CONFIG:Debug>:FFXAPI_VALIDATION>)

set(FFX_AUTO_COMPILE_SHADERS ON)
add_subdirectory(../sdk sdk)
target_link_libraries(${SDK_LIB_NAME} PRIVATE ffx_logging ${CMAKE_DL_LIBS})

if(FFX_BUILD_AS_DLL AND FFX_GRAPHICS_API STREQUAL "vk" AND (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_SYSTEM_NAME STREQUAL "Android" OR MINGW))
	target_link_options(${SDK_LIB_NAME} PRIVATE
		"LINKER:--exclude-libs,libSPIRV-Tools.a"
		"LINKER:--exclude-libs,libSPIRV-Tools-opt.a"
		"LINKER:--exclude-libs,libSPIRV-Tools-link.a"
		"LINKER:--exclude-libs,libSPIRV-Tools-lint.a"
		"LINKER:--exclude-libs,libSPIRV-Tools-diff.a"
		"LINKER:--exclude-libs,libSPIRV-Tools-reduce.a")
	if(FFX_CAPTURE_ENABLED)
		target_link_options(${SDK_LIB_NAME} PRIVATE
			"LINKER:--exclude-libs,$<TARGET_FILE_NAME:arm_capture_${FFX_PLATFORM_NAME}>")
	endif()
endif()

if(FFX_FI OR FFX_ALL)
	target_compile_definitions(${SDK_LIB_NAME} PRIVATE
		FFX_FI
		${FFX_FI_SHADER_STAGE_DEFINITIONS}
		${FFX_OF_SHADER_STAGE_DEFINITIONS})
	target_link_libraries(${SDK_LIB_NAME} PRIVATE ffx_frameinterpolation_${FFX_PLATFORM_NAME})
	if(FFX_CAPTURE_ENABLED)
		target_link_libraries(${SDK_LIB_NAME} PRIVATE arm_capture_${FFX_PLATFORM_NAME})
	endif()
endif()

if(FFX_NSS OR FFX_ALL)
	target_compile_definitions(${SDK_LIB_NAME} PRIVATE
		FFX_NSS
		${FFX_NSS_SHADER_STAGE_DEFINITIONS})
	target_link_libraries(${SDK_LIB_NAME} PRIVATE ffx_nss_${FFX_PLATFORM_NAME})
	if(FFX_CAPTURE_ENABLED)
		target_link_libraries(${SDK_LIB_NAME} PRIVATE arm_capture_${FFX_PLATFORM_NAME})
	endif()
endif()


if(FFX_OF OR FFX_ALL)
	target_compile_definitions(${SDK_LIB_NAME} PRIVATE FFX_OF)
	target_link_libraries(${SDK_LIB_NAME} PRIVATE ffx_opticalflow_${FFX_PLATFORM_NAME})
endif()

if(UNIT_TEST)
	target_compile_definitions(${SDK_LIB_NAME} PRIVATE FFX_UNIT_TEST)
endif()

if (FFX_GRAPHICS_API STREQUAL vk)
	find_package(Vulkan REQUIRED)
	target_link_libraries(${SDK_LIB_NAME} PRIVATE Vulkan::Headers ffx_backend_vk_${FFX_PLATFORM_NAME})
	if (ANDROID)
		target_link_libraries(${SDK_LIB_NAME} PRIVATE log)
	endif()
else()
	message(FATAL_ERROR "For now we only support vulkan backend.")
endif()
