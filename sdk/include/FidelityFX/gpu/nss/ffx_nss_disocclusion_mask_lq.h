/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#ifndef GPU_NSS_DISOCCLUSION_MASK_LQ_H
#define GPU_NSS_DISOCCLUSION_MASK_LQ_H

#include "nss/ffx_nss_common_glsl.h"

#if NSS_COMPACT_INPUTS
layout(set = 0, binding = 5) uniform highp texture2D r_prepared_depth;
layout(set = 0, binding = 6) uniform mediump texture2D r_prepared_motion;
#define _PreparedDepthTex  sampler2D(r_prepared_depth, s_PointClamp)
#define _PreparedMotionTex sampler2D(r_prepared_motion, s_PointClamp)
#endif

#if defined(NSS_BIND_SRV_INPUT_DEPTH_TM1)
layout(set = 0, binding = NSS_BIND_SRV_INPUT_DEPTH_TM1) uniform highp utexture2D r_prev_depth;
#define _DepthTm1Tex usampler2D(r_prev_depth, s_PointClamp)
#endif

#if defined(NSS_BIND_UAV_DISOCCLUSION_MASK_LQ)
layout(set = 0, binding = NSS_BIND_UAV_DISOCCLUSION_MASK_LQ, r8) uniform writeonly image2D rw_disocclusion_mask_lq;
#elif defined(NSS_BIND_RENDER_TARGET_DISOCCLUSION_MASK_LQ)
layout(location = NSS_BIND_RENDER_TARGET_DISOCCLUSION_MASK_LQ) out mediump float rw_disocclusion_mask_lq;
#endif

const float kNssLqDisocclusionEps             = 1e-7;
const float kNssLqDisocclusionDepthScale      = 2147483647.0;
const float kNssLqDisocclusionInvDepthScale   = 1.0 / kNssLqDisocclusionDepthScale;
const float kNssLqDisocclusionMotionThreshold = 0.1;

#ifndef NSS_LQ_DISOCCLUSION_DEPTH_GRADIENT_TOLERANCE_SCALE
#define NSS_LQ_DISOCCLUSION_DEPTH_GRADIENT_TOLERANCE_SCALE 1.0
#endif

int32_t2 InputDims()
{
    return cbNSS._InputDims;
}

float2 InvInputDims()
{
    return cbNSS._InvInputDims;
}

float DepthClipRequiredSepScale()
{
    return cbNSS._DepthClipRequiredSepScale;
}

float DepthClipPower()
{
    return cbNSS._DepthClipPower;
}

int32_t2 MaskOutputDims()
{
    return cbNSS._DepthTm1Size;
}

float2 InvDepthSize()
{
    return cbNSS._InvDepthTm1Size;
}

void WriteDisocclusionMaskLqOut(int32_t2 pixel, float mask)
{
#if defined(NSS_BIND_UAV_DISOCCLUSION_MASK_LQ)
    imageStore(rw_disocclusion_mask_lq, pixel, float4(mask));
#elif defined(NSS_BIND_RENDER_TARGET_DISOCCLUSION_MASK_LQ)
    rw_disocclusion_mask_lq = mask;
#endif
}

void DisocclusionFindDepthMotion4x4(int32_t2 dst_pos, out float closest_depth, out float2 closest_motion, out float local_view_depth_range)
{
#if NSS_COMPACT_INPUTS
    float2 prepared_depth  = texelFetch(_PreparedDepthTex, dst_pos, 0).xy;
    closest_depth          = prepared_depth.x;
    closest_motion         = CancelMotionVectorJitter(texelFetch(_PreparedMotionTex, dst_pos, 0).xy * MotionVectorScale());
    local_view_depth_range = prepared_depth.y;
#else
    int32_t2 depth_size     = MaskOutputDims();
    int32_t2 shift          = int32_t2(1) + int32_t2(greaterThanEqual(InputDims(), depth_size * int32_t(3)));
    int32_t2 src_rem        = InputDims() - (depth_size << shift);
    int32_t2 src_base       = (dst_pos << shift) + int32_t2(float2(dst_pos * src_rem) * InvDepthSize() + float2(1e-6));
    int32_t2 src_pos        = clamp(src_base, int32_t2(0), InputDims() - int32_t2(1));

    closest_depth  = texelFetch(_DepthTex, src_pos, 0).r;
    closest_motion = texelFetch(_MotionTex, src_pos, 0).xy * MotionVectorScale();

    // Grazing planes can span a large view-depth range inside one LQ footprint.
    float src_view_depth = GetViewSpaceDepth(closest_depth);
    float min_view_depth = src_view_depth;
    float max_view_depth = src_view_depth;

    for (int y = 0; y < 4; ++y)
    {
        for (int x = 0; x < 4; ++x)
        {
            int32_t2 sample_pos = src_base + int32_t2(x, y);
            if (IsOnScreen(sample_pos, InputDims()))
            {
                float sample_depth      = texelFetch(_DepthTex, sample_pos, 0).r;
                float sample_view_depth = GetViewSpaceDepth(sample_depth);
                min_view_depth          = min(min_view_depth, sample_view_depth);
                max_view_depth          = max(max_view_depth, sample_view_depth);
                if (NSS_NEAREST_STEP(closest_depth, sample_depth) > 0.0)
                {
                    closest_depth  = sample_depth;
                    closest_motion = texelFetch(_MotionTex, sample_pos, 0).xy * MotionVectorScale();
                }
            }
        }
    }

    closest_motion           = CancelMotionVectorJitter(closest_motion);
    local_view_depth_range   = max_view_depth - min_view_depth;
#endif
}

float DisocclusionComputeDepthClip(float2 uv, float current_depth, float local_view_depth_range, int32_t2 depth_size)
{
    const float bilinear_weight_threshold = 0.1;
#if NSS_COMPACT_INPUTS
    float current_view_depth = current_depth;
#else
    float current_view_depth = GetViewSpaceDepth(current_depth);
#endif
    // Allow same-surface 4x4 depth slope before treating the min-depth envelope as a disocclusion.
    float    local_depth_tolerance = local_view_depth_range * NSS_LQ_DISOCCLUSION_DEPTH_GRADIENT_TOLERANCE_SCALE;
    float2   sample_px             = (uv * float2(depth_size)) - float2(0.5);
    int32_t2 sample_base           = int32_t2(floor(sample_px));
    float2   sample_frac           = fract(sample_px);

    float w00 = (1.0 - sample_frac.x) * (1.0 - sample_frac.y);
    float w10 = sample_frac.x * (1.0 - sample_frac.y);
    float w01 = (1.0 - sample_frac.x) * sample_frac.y;
    float w11 = sample_frac.x * sample_frac.y;

    float f_depth      = 0.0;
    float f_weight_sum = 0.0;

#define NSS_DEPTH_CLIP_SAMPLE_BLOCK_LQ(SAMPLE_POS, SAMPLE_WEIGHT)                                                       \
    {                                                                                                                   \
        int32_t2 sample_pos = (SAMPLE_POS);                                                                             \
        float    weight     = (SAMPLE_WEIGHT);                                                                          \
        bool     onscreen   = IsOnScreen(sample_pos, depth_size);                                                       \
        f_weight_sum += onscreen ? 0.0 : weight;                                                                        \
        if (onscreen && weight > bilinear_weight_threshold)                                                             \
        {                                                                                                               \
            float prev_depth      = float(texelFetch(_DepthTm1Tex, sample_pos, 0).r) * kNssLqDisocclusionInvDepthScale; \
            float prev_view_depth = GetViewSpaceDepth(prev_depth);                                                      \
            float depth_diff      = current_view_depth - prev_view_depth;                                               \
            if (depth_diff > 0.0)                                                                                       \
            {                                                                                                           \
                float depth_threshold = max(current_view_depth, prev_view_depth);                                       \
                float required_sep    = (DepthClipRequiredSepScale() * depth_threshold) + local_depth_tolerance;        \
                float sep_ratio       = saturate(required_sep / max(depth_diff, kNssLqDisocclusionEps));                \
                f_depth += pow(sep_ratio, DepthClipPower()) * weight;                                                   \
                f_weight_sum += weight;                                                                                 \
            }                                                                                                           \
        }                                                                                                               \
    }

    NSS_DEPTH_CLIP_SAMPLE_BLOCK_LQ(sample_base + int32_t2(0, 0), w00);
    NSS_DEPTH_CLIP_SAMPLE_BLOCK_LQ(sample_base + int32_t2(1, 0), w10);
    NSS_DEPTH_CLIP_SAMPLE_BLOCK_LQ(sample_base + int32_t2(0, 1), w01);
    NSS_DEPTH_CLIP_SAMPLE_BLOCK_LQ(sample_base + int32_t2(1, 1), w11);

#undef NSS_DEPTH_CLIP_SAMPLE_BLOCK_LQ

    return f_weight_sum > 0.0 ? saturate(1.0 - f_depth / f_weight_sum) : 0.0;
}

void DisocclusionMaskLq(int32_t2 pixel)
{
    int32_t2 depth_size = MaskOutputDims();
    if (any(greaterThanEqual(pixel, depth_size)))
    {
        return;
    }

    float  current_depth          = 0.0;
    float2 motion                 = float2(0.0);
    float  local_view_depth_range = 0.0;
    DisocclusionFindDepthMotion4x4(pixel, current_depth, motion, local_view_depth_range);

    float2 inv_depth_size      = InvDepthSize();
    float2 uv                  = (float2(pixel) + float2(0.5)) * inv_depth_size;
    float2 motion_depth_pixels = motion * (float2(depth_size) * InvInputDims());
    motion_depth_pixels *= float(length(motion) > kNssLqDisocclusionMotionThreshold);

    // The MV is in backward direction.
    float2 reproj_uv = uv + (motion_depth_pixels * inv_depth_size);
    float  mask      = DisocclusionComputeDepthClip(reproj_uv, current_depth, local_view_depth_range, depth_size);
    WriteDisocclusionMaskLqOut(pixel, mask);
}

#endif
