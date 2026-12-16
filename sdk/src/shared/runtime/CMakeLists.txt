# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

# Compile into each consumer to preserve per-library logging state without a runtime DLL.
add_library(ng_runtime INTERFACE)
target_sources(ng_runtime INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/NGLayerLogging.cpp")
target_include_directories(ng_runtime INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_features(ng_runtime INTERFACE cxx_std_17)
if(ANDROID)
    target_link_libraries(ng_runtime INTERFACE log)
endif()
