/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#ifndef GPU_NSS_DEPTH_SCATTER_COMMON_H
#define GPU_NSS_DEPTH_SCATTER_COMMON_H

#include "nss/ffx_nss_common_glsl.h"

int32_t2 InputDims()
{
    return cbNSS._InputDims;
}

float2 InvInputDims()
{
    return cbNSS._InvInputDims;
}

int32_t2 OutputDims()
{
    return cbNSS._DepthTm1Size;
}

float2 InvOutputDims()
{
    return cbNSS._InvDepthTm1Size;
}

// Keep shader division: CPU reciprocal rounding can move a gather footprint.
float2 Scale()
{
    return float2(InputDims()) / float2(OutputDims());
}

float2 InvScale()
{
    return float2(OutputDims()) / float2(InputDims());
}

const float kDepthIntScale           = 2147483647.0;
const float kBilinearWeightThreshold = 0.1;
const float kMotionThreshold         = 0.1;

#define NSS_DEPTH_SCATTER_MODE 0

void StoreReconstructedDepth(int32_t2 pixel, float depth)
{
    uint32_t i_depth = uint32_t(clamp(depth, 0.0, 1.0) * kDepthIntScale);
#if REVERSE_Z
    imageAtomicMax(rw_reconstructed_prev_depth, pixel, i_depth);
#else
    imageAtomicMin(rw_reconstructed_prev_depth, pixel, i_depth);
#endif
}

void ReconstructPrevDepth(float depth, float2 reproj_uv)
{
    int32_t2 out_size = OutputDims();
#if NSS_DEPTH_SCATTER_MODE == 1
    float2   px      = reproj_uv * float2(out_size) - float2(0.5);
    int32_t2 base    = int32_t2(floor(px));
    float2   frac_px = fract(px);
    int32_t2 nearest = base + int32_t2(int32_t(frac_px.x >= 0.5), int32_t(frac_px.y >= 0.5));
    if (IsOnScreen(nearest, out_size))
        StoreReconstructedDepth(nearest, depth);
#else
    BilinearSamplingData bilinear = GetBilinearSamplingData(reproj_uv, out_size);
    for (int32_t i = 0; i < 4; ++i)
    {
        float    weight    = bilinear.fWeights[i];
        int32_t2 store_pos = bilinear.iBasePos + bilinear.iOffsets[i];
        if (weight > kBilinearWeightThreshold && IsOnScreen(store_pos, out_size))
            StoreReconstructedDepth(store_pos, depth);
    }
#endif
}

void ScatterDepthMotion(int32_t2 pixel, float depth, float2 selected_motion)
{
    selected_motion = CancelMotionVectorJitter(selected_motion);
    float2 uv       = (float2(pixel) + float2(0.5)) * InvOutputDims();
    float2 motion   = selected_motion * InvScale();
#if NSS_DEPTH_SCATTER_QUARTER_RES_INPUT
    motion *= float(length(selected_motion) > kMotionThreshold);
#else
    motion *= float(length(motion) > kMotionThreshold);
#endif
    motion *= InvOutputDims();
    ReconstructPrevDepth(depth, uv + motion);
}

#endif
