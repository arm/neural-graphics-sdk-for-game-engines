# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

add_library(sample_common OBJECT
	exr_image.cpp
	exr_image.h
	dataset_metadata.h)

target_include_directories(sample_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(sample_common PRIVATE framework)

if(NOT CMAKE_CROSSCOMPILING AND NOT ANDROID)
	add_executable(dataset_metadata_test ../../tests/dataset_metadata_test.cpp)
	target_compile_features(dataset_metadata_test PRIVATE cxx_std_20)
	target_include_directories(dataset_metadata_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
	target_link_libraries(dataset_metadata_test PRIVATE tinygltf)
	add_test(NAME dataset_metadata COMMAND dataset_metadata_test)
endif()
