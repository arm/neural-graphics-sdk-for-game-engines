/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#ifndef GPU_NSS_DEPTH_SCATTER_H
#define GPU_NSS_DEPTH_SCATTER_H

#include "nss/ffx_nss_depth_scatter_common.h"

// NSS assume motion texture in pixel space, sdk need to use motion vector scale for other cases.
float4 GatherMotionXQuadTLBR(int32_t2 base, float2 inv_size)
{
    float4 motion_raw = textureGather(_MotionTex, GatherQuadUvFromTL(base, inv_size), 0).wzxy;
    return motion_raw * float4(MotionVectorScale().x);
}

float4 GatherMotionYQuadTLBR(int32_t2 base, float2 inv_size)
{
    float4 motion_raw = textureGather(_MotionTex, GatherQuadUvFromTL(base, inv_size), 1).wzxy;
    return motion_raw * float4(MotionVectorScale().y);
}

void DepthScatter(int32_t2 pixel)
{
    //-------------------------------------------------------------------------
    // 1) Dispatch guard and UV setup
    //    Output dimensions are the depth scatter texture size, not upscale size.
    //-------------------------------------------------------------------------
    if (any(greaterThanEqual(pixel, OutputDims())))
    {
        return;
    }

    float2 uv = (float2(pixel) + float2(0.5)) * InvOutputDims();

    //-------------------------------------------------------------------------
    // 2) Select the nearest source sample inside the source footprint
    //-------------------------------------------------------------------------
    int32_t2 src_size     = InputDims();
    float2   inv_src_size = InvInputDims();
#if NSS_DEPTH_SCATTER_QUARTER_RES_INPUT
    int32_t2 src_rem  = src_size - (OutputDims() << int32_t(2));
    int32_t2 src_base = (pixel << int32_t(2)) + int32_t2(float2(pixel * src_rem) * InvOutputDims() + float2(1e-6));

    float4 d00 = GatherDepthQuadTLBR(src_base + int32_t2(0, 0), inv_src_size);
    float4 x00 = GatherMotionXQuadTLBR(src_base + int32_t2(0, 0), inv_src_size);
    float4 y00 = GatherMotionYQuadTLBR(src_base + int32_t2(0, 0), inv_src_size);
    float4 d10 = GatherDepthQuadTLBR(src_base + int32_t2(2, 0), inv_src_size);
    float4 x10 = GatherMotionXQuadTLBR(src_base + int32_t2(2, 0), inv_src_size);
    float4 y10 = GatherMotionYQuadTLBR(src_base + int32_t2(2, 0), inv_src_size);
    float4 d01 = GatherDepthQuadTLBR(src_base + int32_t2(0, 2), inv_src_size);
    float4 x01 = GatherMotionXQuadTLBR(src_base + int32_t2(0, 2), inv_src_size);
    float4 y01 = GatherMotionYQuadTLBR(src_base + int32_t2(0, 2), inv_src_size);
    float4 d11 = GatherDepthQuadTLBR(src_base + int32_t2(2, 2), inv_src_size);
    float4 x11 = GatherMotionXQuadTLBR(src_base + int32_t2(2, 2), inv_src_size);
    float4 y11 = GatherMotionYQuadTLBR(src_base + int32_t2(2, 2), inv_src_size);

    float3 result = float3(x00.x, y00.x, d00.x);

#define NSS_UPDATE_NEAREST_STEP(OFF_X, OFF_Y, DEPTH, MOTION_X, MOTION_Y)                     \
    {                                                                                        \
        int32_t2 _src  = src_base + int32_t2((OFF_X), (OFF_Y));                              \
        float    _d    = (DEPTH);                                                            \
        float    _take = float(IsOnScreen(_src, src_size)) * NSS_NEAREST_STEP(result.z, _d); \
        result         = mix(result, float3((MOTION_X), (MOTION_Y), _d), _take);             \
    }

    NSS_UPDATE_NEAREST_STEP(1, 0, d00.y, x00.y, y00.y);
    NSS_UPDATE_NEAREST_STEP(0, 1, d00.z, x00.z, y00.z);
    NSS_UPDATE_NEAREST_STEP(1, 1, d00.w, x00.w, y00.w);
    NSS_UPDATE_NEAREST_STEP(2, 0, d10.x, x10.x, y10.x);
    NSS_UPDATE_NEAREST_STEP(3, 0, d10.y, x10.y, y10.y);
    NSS_UPDATE_NEAREST_STEP(2, 1, d10.z, x10.z, y10.z);
    NSS_UPDATE_NEAREST_STEP(3, 1, d10.w, x10.w, y10.w);
    NSS_UPDATE_NEAREST_STEP(0, 2, d01.x, x01.x, y01.x);
    NSS_UPDATE_NEAREST_STEP(1, 2, d01.y, x01.y, y01.y);
    NSS_UPDATE_NEAREST_STEP(0, 3, d01.z, x01.z, y01.z);
    NSS_UPDATE_NEAREST_STEP(1, 3, d01.w, x01.w, y01.w);
    NSS_UPDATE_NEAREST_STEP(2, 2, d11.x, x11.x, y11.x);
    NSS_UPDATE_NEAREST_STEP(3, 2, d11.y, x11.y, y11.y);
    NSS_UPDATE_NEAREST_STEP(2, 3, d11.z, x11.z, y11.z);
    NSS_UPDATE_NEAREST_STEP(3, 3, d11.w, x11.w, y11.w);

#undef NSS_UPDATE_NEAREST_STEP
#else
    int32_t2 src_base = int32_t2(floor(uv * float2(src_size) - float2(0.5)));

    float4 dquad = GatherDepthQuadTLBR(src_base, inv_src_size);
    float4 xquad = GatherMotionXQuadTLBR(src_base, inv_src_size);
    float4 yquad = GatherMotionYQuadTLBR(src_base, inv_src_size);

    float3 result = float3(xquad.x, yquad.x, dquad.x);
    result        = mix(result, float3(xquad.y, yquad.y, dquad.y), NSS_NEAREST_STEP(result.z, dquad.y));
    result        = mix(result, float3(xquad.z, yquad.z, dquad.z), NSS_NEAREST_STEP(result.z, dquad.z));
    result        = mix(result, float3(xquad.w, yquad.w, dquad.w), NSS_NEAREST_STEP(result.z, dquad.w));
#endif

    //-------------------------------------------------------------------------
    // 3) Motion conditioning and reprojection
    //    Motion from texture is in input (render) pixel space; convert to
    //    scatter-output UV space for reprojection.
    //-------------------------------------------------------------------------
    ScatterDepthMotion(pixel, result.z, result.xy);
}
#endif
