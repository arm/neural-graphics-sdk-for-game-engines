# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

include_guard(GLOBAL)

function(ffx_validate_output_root value)
    string(FIND "${value}" ";" _semicolon_pos)
    if(ARGC GREATER 1 OR NOT _semicolon_pos EQUAL -1)
        message(FATAL_ERROR
            "FFX_OUTPUT_ROOT must not contain ';' because CMake treats semicolons as list separators: ${ARGV}")
    endif()
endfunction()

function(ffx_set_output_root base_directory)
    if(NOT DEFINED FFX_OUTPUT_ROOT OR "${FFX_OUTPUT_ROOT}" STREQUAL "")
        set(_ffx_output_root "${base_directory}/bin")
    else()
        set(_ffx_output_root "${FFX_OUTPUT_ROOT}")
    endif()
    ffx_validate_output_root("${_ffx_output_root}")
    if(NOT IS_ABSOLUTE "${_ffx_output_root}")
        get_filename_component(
            _ffx_output_root "${_ffx_output_root}" ABSOLUTE BASE_DIR "${base_directory}"
        )
        ffx_validate_output_root("${_ffx_output_root}")
    endif()

    set(FFX_OUTPUT_ROOT "${_ffx_output_root}" CACHE PATH
        "Output root directory for SDK libraries and NG layer artifacts" FORCE)
    set(FFX_OUTPUT_ROOT "${_ffx_output_root}" PARENT_SCOPE)
endfunction()
