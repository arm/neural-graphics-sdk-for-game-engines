/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#ifndef GPU_NSS_COMPACT_PREPARE_H
#define GPU_NSS_COMPACT_PREPARE_H

#include "nss/ffx_nss_depth_scatter_common.h"

layout(location = 0) out highp vec2 rw_prepared_depth;
layout(location = 1) out highp vec2 rw_prepared_motion;

void SelectCompactNearestIdx(int candidate_idx, float candidate_depth, ivec2 base, ivec2 size, inout int nearest_idx, inout float nearest_depth)
{
    ivec2 offset  = ivec2(candidate_idx & 3, candidate_idx >> 2);
    bool  take    = IsOnScreen(base + offset, size) && NSS_NEAREST_STEP(nearest_depth, candidate_depth) > 0.0;
    nearest_idx   = take ? candidate_idx : nearest_idx;
    nearest_depth = take ? candidate_depth : nearest_depth;
}

void CompactPrepare(ivec2 pixel)
{
    ivec2 size     = InputDims();
    vec2  inv_size = InvInputDims();
    ivec2 src_rem  = size - (OutputDims() << 2);
    ivec2 base     = (pixel << 2) + ivec2(vec2(pixel * src_rem) * InvOutputDims() + vec2(1e-6));
    vec4  md00     = GatherDepthQuadTLBR(base, inv_size);
    vec4  md10     = GatherDepthQuadTLBR(base + ivec2(2, 0), inv_size);
    vec4  md01     = GatherDepthQuadTLBR(base + ivec2(0, 2), inv_size);
    vec4  md11     = GatherDepthQuadTLBR(base + ivec2(2, 2), inv_size);

    int   nearest_idx   = 0;
    float nearest_depth = md00.x;

    // Mask and scatter use different last-candidate tie orders.
    SelectCompactNearestIdx(1, md00.y, base, size, nearest_idx, nearest_depth);
    SelectCompactNearestIdx(2, md10.x, base, size, nearest_idx, nearest_depth);
    SelectCompactNearestIdx(3, md10.y, base, size, nearest_idx, nearest_depth);
    SelectCompactNearestIdx(4, md00.z, base, size, nearest_idx, nearest_depth);
    SelectCompactNearestIdx(5, md00.w, base, size, nearest_idx, nearest_depth);
    SelectCompactNearestIdx(6, md10.z, base, size, nearest_idx, nearest_depth);
    SelectCompactNearestIdx(7, md10.w, base, size, nearest_idx, nearest_depth);
    SelectCompactNearestIdx(8, md01.x, base, size, nearest_idx, nearest_depth);
    SelectCompactNearestIdx(9, md01.y, base, size, nearest_idx, nearest_depth);
    SelectCompactNearestIdx(10, md11.x, base, size, nearest_idx, nearest_depth);
    SelectCompactNearestIdx(11, md11.y, base, size, nearest_idx, nearest_depth);
    SelectCompactNearestIdx(12, md01.z, base, size, nearest_idx, nearest_depth);
    SelectCompactNearestIdx(13, md01.w, base, size, nearest_idx, nearest_depth);
    SelectCompactNearestIdx(14, md11.z, base, size, nearest_idx, nearest_depth);
    SelectCompactNearestIdx(15, md11.w, base, size, nearest_idx, nearest_depth);

    ivec2 nearest_pos = clamp(base + ivec2(nearest_idx & 3, nearest_idx >> 2), ivec2(0), size - ivec2(1));
    // Preserve projection-before-reduction: the reduced-device-depth shortcut
    // changed warm-history disocclusion in the x1.7 replay.
    vec4  view00   = vec4(GetViewSpaceDepth(md00.x), GetViewSpaceDepth(md00.y), GetViewSpaceDepth(md00.z), GetViewSpaceDepth(md00.w));
    vec4  view10   = vec4(GetViewSpaceDepth(md10.x), GetViewSpaceDepth(md10.y), GetViewSpaceDepth(md10.z), GetViewSpaceDepth(md10.w));
    vec4  view01   = vec4(GetViewSpaceDepth(md01.x), GetViewSpaceDepth(md01.y), GetViewSpaceDepth(md01.z), GetViewSpaceDepth(md01.w));
    vec4  view11   = vec4(GetViewSpaceDepth(md11.x), GetViewSpaceDepth(md11.y), GetViewSpaceDepth(md11.z), GetViewSpaceDepth(md11.w));
    vec4  min4     = min(min(view00, view10), min(view01, view11));
    vec4  max4     = max(max(view00, view10), max(view01, view11));
    float min_view = min(min(min4.x, min4.y), min(min4.z, min4.w));
    float max_view = max(max(max4.x, max4.y), max(max4.z, max4.w));

    int   scatter_idx   = 0;
    float scatter_depth = md00.x;
    SelectCompactNearestIdx(1, md00.y, base, size, scatter_idx, scatter_depth);
    SelectCompactNearestIdx(4, md00.z, base, size, scatter_idx, scatter_depth);
    SelectCompactNearestIdx(5, md00.w, base, size, scatter_idx, scatter_depth);
    SelectCompactNearestIdx(2, md10.x, base, size, scatter_idx, scatter_depth);
    SelectCompactNearestIdx(3, md10.y, base, size, scatter_idx, scatter_depth);
    SelectCompactNearestIdx(6, md10.z, base, size, scatter_idx, scatter_depth);
    SelectCompactNearestIdx(7, md10.w, base, size, scatter_idx, scatter_depth);
    SelectCompactNearestIdx(8, md01.x, base, size, scatter_idx, scatter_depth);
    SelectCompactNearestIdx(9, md01.y, base, size, scatter_idx, scatter_depth);
    SelectCompactNearestIdx(12, md01.z, base, size, scatter_idx, scatter_depth);
    SelectCompactNearestIdx(13, md01.w, base, size, scatter_idx, scatter_depth);
    SelectCompactNearestIdx(10, md11.x, base, size, scatter_idx, scatter_depth);
    SelectCompactNearestIdx(11, md11.y, base, size, scatter_idx, scatter_depth);
    SelectCompactNearestIdx(14, md11.z, base, size, scatter_idx, scatter_depth);
    SelectCompactNearestIdx(15, md11.w, base, size, scatter_idx, scatter_depth);

    ivec2 scatter_pos    = clamp(base + ivec2(scatter_idx & 3, scatter_idx >> 2), ivec2(0), size - ivec2(1));
    vec2  mask_motion    = texelFetch(_MotionTex, nearest_pos, 0).xy;
    vec2  scatter_motion = all(equal(scatter_pos, nearest_pos)) ? mask_motion : texelFetch(_MotionTex, scatter_pos, 0).xy;
    float near_view      = GetViewSpaceDepth(nearest_depth);
    rw_prepared_depth    = vec2(near_view, max_view - min_view);
    rw_prepared_motion   = mask_motion;
    ScatterDepthMotion(pixel, scatter_depth, scatter_motion * MotionVectorScale());
}

#endif
