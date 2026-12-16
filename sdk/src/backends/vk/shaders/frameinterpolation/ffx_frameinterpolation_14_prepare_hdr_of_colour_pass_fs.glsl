/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#version 460
#extension GL_EXT_shader_8bit_storage : require
#extension GL_EXT_shader_16bit_storage : require
#extension GL_EXT_samplerless_texture_functions : require
#extension GL_EXT_shader_explicit_arithmetic_types : require
#extension GL_EXT_shader_explicit_arithmetic_types_int8 : require
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
#extension GL_EXT_shader_explicit_arithmetic_types_float32 : require
#extension GL_GOOGLE_include_directive : enable

#define FFX_ARM_FRAMEINTERPOLATION_BIND_SRV_CURRENT_INTERPOLATION_SOURCE 0
#define FFX_ARM_FRAMEINTERPOLATION_BIND_SRV_PREVIOUS_INTERPOLATION_SOURCE 1
#define FFX_ARM_FRAMEINTERPOLATION_BIND_RENDER_TARGET_OF_COLOUR_P1 0
#define FFX_ARM_FRAMEINTERPOLATION_BIND_RENDER_TARGET_OF_COLOUR_M1 1
#define FFX_ARM_FRAMEINTERPOLATION_BIND_CB_FRAMEINTERPOLATION 2

#include "frameinterpolation/ffx_frameinterpolation_callbacks_glsl.h"

void main()
{
    int32_t2 outputPixel = int32_t2(gl_FragCoord.xy);
    float2 scale = float2(DisplaySize()) * OfInputSizeRcp();
    int32_t2 sourcePixel = clamp(int32_t2(round((float2(outputPixel) + 0.5) * scale - 0.5)), int32_t2(0), DisplaySize() - 1);
    float3 current = LoadCurrentBackbufferLinear(sourcePixel);
    float3 previous = current;
    if (!Reset())
        previous = LoadPreviousBackbufferLinear(sourcePixel);
    StoreOfColourP1(outputPixel, FFX_MIN16_F3(HdrMap(current)));
    StoreOfColourM1(outputPixel, HdrMap(previous));
}
