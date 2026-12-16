/*
 * SPDX-FileCopyrightText: Copyright 2025-2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#ifndef GPU_NSS_PREPROCESS_H
#define GPU_NSS_PREPROCESS_H

#include "nss/ffx_nss_common_glsl.h"

//=========================================================================
// Resource bindings exclusively used in the preprocess pass
//=========================================================================

//-------------------------------------------------------------------------
// Input: DepthOffset tm1 (aka NearestDepthCoordTm1Tex)
//-------------------------------------------------------------------------
#if defined(NSS_BIND_SRV_NEAREST_DEPTH_COORD_TM1)
layout(set = 0, binding = NSS_BIND_SRV_NEAREST_DEPTH_COORD_TM1) uniform highp texture2D r_input_nearest_depth_coord_tm1;
#define _NearestDepthCoordTm1Tex sampler2D(r_input_nearest_depth_coord_tm1, s_LinearClamp)
#endif

//-------------------------------------------------------------------------
// Input: Prev-feedback-tensor
//-------------------------------------------------------------------------
#if defined(NSS_BIND_SRV_FEEDBACK_TENSOR)
layout(set = 0, binding = NSS_BIND_SRV_FEEDBACK_TENSOR) uniform lowp texture2D r_temporal_feedback_tensor;
#define _FeedbackTensor sampler2D(r_temporal_feedback_tensor, s_LinearClamp)
#endif

//-------------------------------------------------------------------------
// Input: Prev-luma-deriv
//-------------------------------------------------------------------------
#if defined(NSS_BIND_SRV_LUMA_DERIV_TM1)
layout(set = 0, binding = NSS_BIND_SRV_LUMA_DERIV_TM1) uniform lowp texture2D r_prev_luma_deriv;
#define _LumaDerivTm1Tex sampler2D(r_prev_luma_deriv, s_LinearClamp)
#endif

//-------------------------------------------------------------------------
// Input: Prev-depth (R32_UINT, written by depth scatter via imageAtomicMin)
//-------------------------------------------------------------------------
#if defined(NSS_BIND_SRV_INPUT_DEPTH_TM1)
layout(set = 0, binding = NSS_BIND_SRV_INPUT_DEPTH_TM1) uniform highp utexture2D r_prev_depth;
#define _DepthTm1Tex usampler2D(r_prev_depth, s_PointClamp)
#endif

//-------------------------------------------------------------------------
// Input: Low-quality disocclusion mask (used by half-res preprocess path)
//-------------------------------------------------------------------------
#if defined(NSS_BIND_SRV_DISOCCLUSION_MASK_LQ)
layout(set = 0, binding = NSS_BIND_SRV_DISOCCLUSION_MASK_LQ) uniform highp texture2D r_disocclusion_mask_lq;
#define _DisocclusionMaskLQTex sampler2D(r_disocclusion_mask_lq, s_LinearClamp)
#endif

//-------------------------------------------------------------------------
// Output: Luma-deriv history/state
//-------------------------------------------------------------------------
#if defined(NSS_BIND_UAV_LUMA_DERIV)
#if NSS_YCOCG_LUMA_DERIVATIVE
layout(set = 0, binding = NSS_BIND_UAV_LUMA_DERIV, rgba8_snorm) uniform writeonly image2D rw_luma_deriv;
#else
layout(set = 0, binding = NSS_BIND_UAV_LUMA_DERIV, rg8) uniform writeonly lowp image2D rw_luma_deriv;
#endif  // NSS_YCOCG_LUMA_DERIVATIVE
#elif defined(NSS_BIND_RENDER_TARGET_LUMA_DERIV)
layout(location = NSS_BIND_RENDER_TARGET_LUMA_DERIV) out FfxFloat32x4 rw_luma_deriv;
#endif

//-------------------------------------------------------------------------
// Output: Depth Offset (aka NearestDepthCoordOut)
//-------------------------------------------------------------------------
#if defined(NSS_BIND_UAV_NEAREST_DEPTH_COORD)
#if NSS_PACKED_NEAREST_OFFSET_QUAD
layout(set = 0, binding = NSS_BIND_UAV_NEAREST_DEPTH_COORD, rg8) uniform mediump image2D rw_nearest_depth_coord_out;
#else
layout(set = 0, binding = NSS_BIND_UAV_NEAREST_DEPTH_COORD, r8) uniform mediump image2D rw_nearest_depth_coord_out;
#endif
#elif defined(NSS_BIND_RENDER_TARGET_NEAREST_DEPTH_COORD)
layout(location = NSS_BIND_RENDER_TARGET_NEAREST_DEPTH_COORD) out FfxFloat32x4 rw_nearest_depth_coord_out;
#endif

//-------------------------------------------------------------------------
// Output: Preprocessed-tensor: uses native tensor if tensor ops supported,
//         otherwise alias the same memory as a std430 SSBO buffer.
//-------------------------------------------------------------------------
#if defined(NSS_BIND_PREPROCESS_INPUT_TENSOR)
#if NSS_SUPPORT_TENSOR
layout(set = 0, binding = NSS_BIND_PREPROCESS_INPUT_TENSOR) uniform tensorARM<tensor_t, 4> rw_preprocessed_tensor;
#define _PreprocessTensor rw_preprocessed_tensor
#else
layout(set = 0, binding = NSS_BIND_PREPROCESS_INPUT_TENSOR, std430) buffer PreprocessInputTensorBuffer
{
    int8_t4 data[];
}
rw_preprocessed_tensor_buffer;
#endif
#endif

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------
const float kEps               = 1e-7;
const float kDepthScale        = 2147483647.0;
const float kInvDepthScale     = 1.0 / kDepthScale;
const float kMotionThreshold   = 0.1;
const float kMotionThresholdSq = kMotionThreshold * kMotionThreshold;

// QAT metadata for _PreprocessTensor (SINT)
#if NSS_USE_SPARSE_2X2_FILTER
// Mid/low model
const half2 kPreprocessQuant   = half2(1.0 / 0.003919049631804228, -128.0);
const half2 kPreprocessDequant = half2(0.003919049631804228, -128.0);
#else
// High model
const half2 kPreprocessQuant   = half2(1.0 / 0.003912401385605335, -128.0);
const half2 kPreprocessDequant = half2(0.003912401385605335, -128.0);
#endif

// Temporal feedback stored as SNORM alias: convert sampled [-1,1] back to model [0,1] domain.
const half2 kTemporalFeedbackQuant = half2(0.49999999813735485, -1.0);

#if !NSS_YCOCG_LUMA_DERIVATIVE
const half kDerivativeDisThresh = 0.01HF;
const half kDerivMin            = 0.05HF;
const half kDerivMax            = 0.3HF;
const half kDerivAlpha          = 0.1HF;
#endif  // !NSS_YCOCG_LUMA_DERIVATIVE

float2 InvDepthTm1Size()
{
    return cbNSS._InvDepthTm1Size;
}

float DepthClipRequiredSepScale()
{
    return cbNSS._DepthClipRequiredSepScale;
}

float DepthClipPower()
{
    return cbNSS._DepthClipPower;
}

// The input dims is the LR input resolution
int32_t2 InputDims()
{
    return cbNSS._InputDims;
}

float2 InvInputDims()
{
    return cbNSS._InvInputDims;
}

// The padded tensor input size
int32_t2 PaddedDims()
{
    return cbNSS._InputTensorSize;
}

float2 InvPaddedDims()
{
    return cbNSS._InputTensorSizeRcp;
}

// We should use unppaded size here
int32_t2 OutputDims()
{
#if NSS_PREPROCESS_HALF_RES_INPUT
    return InputDims() / 2;
#else
    return InputDims();
#endif
}

float2 InvOutputDims()
{
#if NSS_PREPROCESS_HALF_RES_INPUT
    return 2.0 * InvInputDims();
#else
    return InvInputDims();
#endif
}

// Preprocess scale: ratio of preprocess dims to LR input dims, eg. preprocess_actual/input
float2 Scale()
{
    return float2(OutputDims()) / float2(InputDims());
}

float2 InvScale()
{
    return float2(InputDims()) / float2(OutputDims());
}

float2 RenderSize()
{
    return float2(InputDims());
}

// ---------------------------------------------------------------------------
// Dimension helpers
// ---------------------------------------------------------------------------
int32_t2 GetProcessDims()
{
    return OutputDims();
}

float2 GetDepthTm1DimsF()
{
    return rcp(max(InvDepthTm1Size(), float2(kEps)));
}

int32_t2 GetDepthTm1DimsI()
{
    return int32_t2(round(GetDepthTm1DimsF()));
}

// ---------------------------------------------------------------------------
// Coordinate utilities
// ---------------------------------------------------------------------------
int32_t ReflectIndex(int32_t coord, int32_t size)
{
    return coord < 0 ? -coord - 1 : (coord >= size ? (2 * size - coord - 1) : coord);
}

int32_t2 ReflectIndex(int32_t2 coord, int32_t2 size)
{
    return int32_t2(ReflectIndex(coord.x, size.x), ReflectIndex(coord.y, size.y));
}

int32_t2 ProcessCoordToInputCoord(int32_t2 process_coord)
{
#if NSS_PREPROCESS_HALF_RES_INPUT
    return clamp(process_coord * int32_t(2) + int32_t2(1), int32_t2(0), InputDims() - int32_t2(1));
#else
    return clamp(process_coord, int32_t2(0), InputDims() - int32_t2(1));
#endif
}

int32_t2 InputCoordToDepthCoord(int32_t2 input_coord)
{
    int32_t2 depth_size = GetDepthTm1DimsI();
    float2   scaled     = (float2(input_coord) + float2(0.5)) * GetDepthTm1DimsF() * InvInputDims();
    return clamp(int32_t2(floor(scaled)), int32_t2(0), depth_size - int32_t2(1));
}

float2 MotionToPaddedUvDelta(float2 motion)
{
#if NSS_PREPROCESS_HALF_RES_INPUT
    return motion * Scale() * InvPaddedDims();
#else
    return motion * InvPaddedDims();
#endif
}

// ---------------------------------------------------------------------------
// Motion load (preprocess): apply MotionVectorScale() to raw texel
// ---------------------------------------------------------------------------
#if defined(NSS_BIND_SRV_INPUT_MOTION_VECTORS)
float2 LoadMotionResolved(int32_t2 pixel)
{
    float2 v = CancelMotionVectorJitter(texelFetch(_MotionTex, pixel, 0).xy * MotionVectorScale());
    v *= float(dot(v, v) > kMotionThresholdSq);
    return v;
}

float2 LoadMotion(int32_t2 pixel)
{
    return LoadMotionResolved(clamp(pixel, int32_t2(0), InputDims() - int32_t2(1)));
}
#endif

// ---------------------------------------------------------------------------
// View-space helpers — NSS v1 versions take explicit device_to_view parameter
// (distinct overloads from the 1-arg GetViewSpaceDepth in ffx_nss_common_glsl.h)
// ---------------------------------------------------------------------------
float GetViewSpaceDepth(float depth, float4 device_to_view)
{
    return device_to_view.y / (depth - device_to_view.x);
}

float3 GetViewSpacePosition(int32_t2 viewport_pos, int32_t2 viewport_size, float device_depth, float4 device_to_view)
{
    float  z   = GetViewSpaceDepth(device_depth, device_to_view);
    float2 ndc = float2(viewport_pos) / float2(viewport_size) * float2(2.0, -2.0) + float2(-1.0, 1.0);
    return float3(device_to_view.z * ndc.x * z, device_to_view.w * ndc.y * z, z);
}

// ---------------------------------------------------------------------------
// Depth dilation: 4×4 neighborhood search
// Keep update order identical to the nss reference shader.
// ---------------------------------------------------------------------------
void SelectPreprocessNearestNibble(bool valid, int32_t candidate_nibble, float candidate_depth, inout int32_t nearest_nibble, inout float nearest_depth)
{
    bool take      = valid && (NSS_NEAREST_STEP(nearest_depth, candidate_depth) > 0.0);
    nearest_nibble = take ? candidate_nibble : nearest_nibble;
    nearest_depth  = take ? candidate_depth : nearest_depth;
}

int32_t2 DecodeNearestDepthCoordNibble(int32_t nibble)
{
    return int32_t2((nibble & 3) - 1, (nibble >> 2) - 1);
}

int32_t FindNearestDepthNibble_4x4_FromQuads(int32_t2 px, int32_t2 size, float4 q00, float4 q10, float4 q01, float4 q11, out float nearest_depth)
{
    bool vx_m1 = px.x > 0;
    bool vx_p1 = px.x + 1 < size.x;
    bool vx_p2 = px.x + 2 < size.x;
    bool vy_m1 = px.y > 0;
    bool vy_p1 = px.y + 1 < size.y;
    bool vy_p2 = px.y + 2 < size.y;

    // Keep the first selection as mix: the Mali compiler otherwise clobbers the
    // initial depth register across the remaining conditional selections.
    bool    take_4         = vx_m1 && (NSS_NEAREST_STEP(q00.w, q00.z) > 0.0);
    int32_t nearest_nibble = take_4 ? 4 : 5;
    float   best_depth     = mix(q00.w, q00.z, float(take_4));

    SelectPreprocessNearestNibble(vy_m1, 1, q00.y, nearest_nibble, best_depth);
    SelectPreprocessNearestNibble(vx_m1 && vy_m1, 0, q00.x, nearest_nibble, best_depth);
    SelectPreprocessNearestNibble(vx_p1, 6, q10.z, nearest_nibble, best_depth);
    SelectPreprocessNearestNibble(vx_p1 && vy_m1, 2, q10.x, nearest_nibble, best_depth);
    SelectPreprocessNearestNibble(vx_p2 && vy_m1, 3, q10.y, nearest_nibble, best_depth);
    SelectPreprocessNearestNibble(vx_p2, 7, q10.w, nearest_nibble, best_depth);
    SelectPreprocessNearestNibble(vy_p1, 9, q01.y, nearest_nibble, best_depth);
    SelectPreprocessNearestNibble(vx_m1 && vy_p1, 8, q01.x, nearest_nibble, best_depth);
    SelectPreprocessNearestNibble(vy_p2, 13, q01.w, nearest_nibble, best_depth);
    SelectPreprocessNearestNibble(vx_m1 && vy_p2, 12, q01.z, nearest_nibble, best_depth);
    SelectPreprocessNearestNibble(vx_p1 && vy_p1, 10, q11.x, nearest_nibble, best_depth);
    SelectPreprocessNearestNibble(vx_p2 && vy_p1, 11, q11.y, nearest_nibble, best_depth);
    SelectPreprocessNearestNibble(vx_p1 && vy_p2, 14, q11.z, nearest_nibble, best_depth);
    SelectPreprocessNearestNibble(vx_p2 && vy_p2, 15, q11.w, nearest_nibble, best_depth);

    nearest_depth = best_depth;
    return nearest_nibble;
}

void FindNearestDepth_4x4_FromPixel(int32_t2 px, int32_t2 size, out float nearest_depth, out int32_t2 nearest_offset)
{
    float2  inv_size = InvInputDims();
    float4  q00      = GatherDepthQuadTLBR(px + int32_t2(-1, -1), inv_size);
    float4  q10      = GatherDepthQuadTLBR(px + int32_t2(+1, -1), inv_size);
    float4  q01      = GatherDepthQuadTLBR(px + int32_t2(-1, +1), inv_size);
    float4  q11      = GatherDepthQuadTLBR(px + int32_t2(+1, +1), inv_size);
    int32_t nibble   = FindNearestDepthNibble_4x4_FromQuads(px, size, q00, q10, q01, q11, nearest_depth);
    nearest_offset   = DecodeNearestDepthCoordNibble(nibble);
}

void FindNearestDepth_4x4(float2 uv, out float nearest_depth, out int32_t2 nearest_offset)
{
    int32_t2 px = int32_t2(uv * float2(InputDims()));
    FindNearestDepth_4x4_FromPixel(px, InputDims(), nearest_depth, nearest_offset);
}

// ---------------------------------------------------------------------------
// Depth-clip: bilinear sample of integer previous-depth buffer
// ---------------------------------------------------------------------------
#if defined(NSS_BIND_SRV_INPUT_DEPTH_TM1)
float ComputeDepthClipInt(float2 uv, float depth_current, float2 render_size, float4 device_to_view)
{
    const float bilinear_weight_threshold = 0.1;
    int32_t2    depth_tm1_size            = GetDepthTm1DimsI();
    float       current_view_depth        = GetViewSpaceDepth(depth_current, device_to_view);

    float2   sample_px   = (uv * float2(depth_tm1_size)) - float2(0.5);
    int32_t2 sample_base = int32_t2(floor(sample_px));
    float2   sample_frac = fract(sample_px);

    float w00 = (1.0 - sample_frac.x) * (1.0 - sample_frac.y);
    float w10 = sample_frac.x * (1.0 - sample_frac.y);
    float w01 = (1.0 - sample_frac.x) * sample_frac.y;
    float w11 = sample_frac.x * sample_frac.y;

    float required_sep_scale = DepthClipRequiredSepScale();
    float depth_clip_power   = DepthClipPower();

    float fDepth     = 0.0;
    float fWeightSum = 0.0;

#define NSS_DEPTH_CLIP_BLOCK(SAMPLE_POS, SAMPLE_WEIGHT)                                                \
    {                                                                                                  \
        int32_t2 sample_pos = (SAMPLE_POS);                                                            \
        float    weight     = (SAMPLE_WEIGHT);                                                         \
        bool     onscreen   = IsOnScreen(sample_pos, depth_tm1_size);                                  \
        fWeightSum += onscreen ? 0.0 : weight;                                                         \
        if (onscreen && weight > bilinear_weight_threshold)                                            \
        {                                                                                              \
            float prev_depth      = float(texelFetch(_DepthTm1Tex, sample_pos, 0).r) * kInvDepthScale; \
            float prev_view_depth = GetViewSpaceDepth(prev_depth, device_to_view);                     \
            float depth_diff      = current_view_depth - prev_view_depth;                              \
            if (depth_diff > 0.0)                                                                      \
            {                                                                                          \
                float depth_threshold = max(current_view_depth, prev_view_depth);                      \
                float required_sep    = required_sep_scale * depth_threshold;                          \
                float sep_ratio       = saturate(required_sep / max(depth_diff, kEps));                \
                fDepth += pow(sep_ratio, depth_clip_power) * weight;                                   \
                fWeightSum += weight;                                                                  \
            }                                                                                          \
        }                                                                                              \
    }

    NSS_DEPTH_CLIP_BLOCK(sample_base + int32_t2(0, 0), w00)
    NSS_DEPTH_CLIP_BLOCK(sample_base + int32_t2(1, 0), w10)
    NSS_DEPTH_CLIP_BLOCK(sample_base + int32_t2(0, 1), w01)
    NSS_DEPTH_CLIP_BLOCK(sample_base + int32_t2(1, 1), w11)

#undef NSS_DEPTH_CLIP_BLOCK

    return fWeightSum > 0.0 ? saturate(1.0 - fDepth / fWeightSum) : 0.0;
}
#endif  // defined(NSS_BIND_SRV_INPUT_DEPTH_TM1)

// ---------------------------------------------------------------------------
// Colour / history / feedback loaders (NSS v1 versions)
// ---------------------------------------------------------------------------
half3 LoadColourUnjittered(float2 uv)
{
    if (NSS_LDR_MODE != 0u)
        return clamp(SafeColour(half3(textureLod(_ColourTex, uv, 0.0).rgb)), half3(0.HF), half3(1.HF));
    return Tonemap(SafeColour(half3(textureLod(_ColourTex, uv, 0.0).rgb) * half3(Exposure())));
}

half3 LoadColourForDerivativeAtResolvedPixel(int32_t2 sample_coord)
{
    half3 c = half3(texelFetch(_ColourTex, sample_coord, 0).rgb);
    if (NSS_LDR_MODE != 0u)
        c = max(c, half3(0.HF));
    else
        c = max(c * Exposure(), half3(0.HF));
    return sqrt(c);
}

half3 LoadColourForDerivativeAtPixel(int32_t2 pixel)
{
    return LoadColourForDerivativeAtResolvedPixel(ReflectIndex(pixel, InputDims()));
}

// ---------------------------------------------------------------------------
// History warp (1-arg): tonemap + exposure-scale for network input
// ---------------------------------------------------------------------------
#if defined(NSS_BIND_SRV_HISTORY_UPSCALED_COLOR)
half3 WarpHistory(float2 uv)
{
    if (NSS_LDR_MODE != 0u)
        return clamp(SafeColour(half3(textureLod(_HistoryTex, uv, 0).rgb)), half3(0.HF), half3(1.HF));
    return Tonemap(SafeColour(half3(textureLod(_HistoryTex, uv, 0).rgb) * Exposure()));
}
#endif

// ---------------------------------------------------------------------------
// Feedback warp (1-arg): load+dequantize+reset gate; (2-arg): add disocclusion mask
// ---------------------------------------------------------------------------
#if defined(NSS_BIND_SRV_FEEDBACK_TENSOR)
half4 WarpFeedback(float2 uv, half disocclusion_mask)
{
    half4 feedback = Dequantize(half4(textureLod(_FeedbackTensor, uv, 0)), kTemporalFeedbackQuant);
    return mix(feedback, half4(0.HF), half(disocclusion_mask > 0.01HF));
}
#endif  // defined(NSS_BIND_SRV_FEEDBACK_TENSOR)

#if defined(NSS_BIND_SRV_LUMA_DERIV_TM1)
half4 LoadDerivativeTm1(float2 uv)
{
    return half4(textureLod(_LumaDerivTm1Tex, uv, 0.0));
}

float2 DerivativeSampleUv(float2 uv)
{
    // Luma derivative is defined over the logical preprocess domain even when
    // the backing image is padded for fragment-path compatibility.
    return uv * (float2(OutputDims()) * InvPaddedDims());
}
#endif

// ---------------------------------------------------------------------------
// Motion detector: normalised motion-magnitude feature in [0,1]
// ---------------------------------------------------------------------------
half CalculateMotionDetector(float2 motion_vector, float2 render_size)
{
    float2 inv_render_size = rcp(render_size);
    float  k_pix_min       = length(inv_render_size);
    float  k_pix_max       = 200.0 * k_pix_min;
    float  k_pix_denom     = rcp(max(k_pix_max - k_pix_min, kEps));

    float2 motion_norm   = motion_vector * inv_render_size;
    float  motion_length = length(motion_norm);
    return half(sqrt((clamp(motion_length, k_pix_min, k_pix_max) - k_pix_min) * k_pix_denom));
}

// ---------------------------------------------------------------------------
// Luma derivative (NSS v1): overload distinct from the float2-first-arg version
// in ffx_nss_common_glsl.h.
// ---------------------------------------------------------------------------
#if NSS_YCOCG_LUMA_DERIVATIVE

// Derivative history is persisted through an R8G8B8A8_SNORM image. These
// constants map between sampled SNORM values and the detector's state:
// Y=[0, 8], Co/Cg=[-8, 8], instability=[0, 1].
const half4 kDerivativeStorageDecodeScale = half4(4.HF, 8.HF, 8.HF, 0.5HF);
const half4 kDerivativeStorageDecodeBias  = half4(4.HF, 0.HF, 0.HF, 0.5HF);
const half4 kDerivativeStorageEncodeScale = half4(0.25HF, 0.125HF, 0.125HF, 2.HF);
const half4 kDerivativeStorageEncodeBias  = half4(-1.HF, 0.HF, 0.HF, -1.HF);
const half4 kDerivativeStorageZeroState   = half4(-1.HF, 0.HF, 0.HF, -1.HF);

half4 RGBToYCoCgDerivativeState(half3 rgb)
{
    half co = rgb.r - rgb.b;
    half t  = rgb.b + co * 0.5HF;
    half cg = rgb.g - t;
    half y  = t + cg * 0.5HF;
    return half4(y, co, cg, 0.HF);
}

half ComputeDerivativeDelta(half4 ycocg_a, half4 ycocg_b, half4 delta_weight)
{
    half4 delta = ycocg_a - ycocg_b;
    return sqrt(dot(delta * delta, delta_weight));
}

half4 DecodeDerivativeStateFromStorage(half4 stored)
{
    // Previous derivative state is sampled from the SNORM history image in
    // [-1, 1]. Decode it back into the detector's YCoCg/instability domain
    // before comparing it against the current frame.
    return stored * kDerivativeStorageDecodeScale + kDerivativeStorageDecodeBias;
}

half4 EncodeDerivativeStateForStorage(half4 state)
{
    // The side-output image is R8G8B8A8_SNORM, not a float history buffer.
    // Encode the HDR-derived YCoCg state into fixed SNORM ranges, while keeping
    // instability linear so the network-visible derivative preserves precision.
    return state * kDerivativeStorageEncodeScale + kDerivativeStorageEncodeBias;
}

half4 EmptyDerivativeStateForStorage()
{
    return kDerivativeStorageZeroState;
}

half4 CalculateLumaDerivative(
    int32_t2 ref_coord, float2 derivative_uv, float2 derivative_inv_dims, half4 deriv_tm1_h, half disocclusion_mask, out half instability_out)
{
    const half  derivative_dis_thresh       = 0.01HF;
    const half4 delta_weight                = half4(1.HF, 1.5625HF, 1.5625HF, 0.HF);
    const half  recall_floor                = 0.065HF;
    const half  recall_ceil                 = 0.420HF;
    const half  excursion_floor             = 0.025HF;
    const half  excursion_ceil              = 0.160HF;
    const half  mean_gate_floor             = 0.070HF;
    const half  mean_gate_ceil              = 0.230HF;
    const half  sustain_cold_floor          = 0.177HF;
    const half  sustain_cold_ceil           = 0.330HF;
    const half  sustain_hot_floor           = 0.157HF;
    const half  sustain_hot_ceil            = 0.305HF;
    const half  sustain_hysteresis_floor    = 0.110HF;
    const half  sustain_hysteresis_ceil     = 0.210HF;
    const half  sustain_support_alpha       = 0.30HF;
    const half  hot_hold_floor              = 0.180HF;
    const half  hot_hold_ceil               = 0.280HF;
    const half  sustain_min_hot_hold        = 0.12HF;
    const half  decay_min_hot_gate          = 0.50HF;
    const half  sustain_strength            = 0.80HF;
    const half  instability_rise_alpha_min  = 0.08HF;
    const half  instability_rise_alpha_max  = 0.22HF;
    const half  instability_fast_fall_alpha = 0.24HF;
    const half  instability_fall_alpha      = 0.05HF;
    const half  spatial_support_scale       = 0.75HF;
    const half  spatial_support_blend       = 0.30HF;
#if NSS_V1_MID_LOW_LUMA_DERIVATIVE
    const half moire_temporal_floor = 0.10HF;
    const half moire_temporal_ceil  = 0.30HF;
    const half moire_range_floor    = 0.99HF;
    const half moire_range_ceil     = 0.999HF;
    const half moire_range_scale    = 0.50HF;
    const half flat_temporal_floor  = 0.015HF;
    const half flat_temporal_ceil   = 0.030HF;
    const half flat_range_floor     = 0.040HF;
    const half flat_range_ceil      = 0.120HF;
    const half flat_blue_floor      = 0.220HF;
    const half flat_blue_ceil       = 0.300HF;
    const half flat_luma_floor      = 0.450HF;
    const half flat_luma_ceil       = 1.050HF;
    const half flat_rgb_b_floor     = 0.800HF;
    const half flat_rgb_b_ceil      = 1.400HF;
    const half flat_flicker_scale   = 0.75HF;
#endif  // NSS_V1_MID_LOW_LUMA_DERIVATIVE

    half4 deriv_tm1           = DecodeDerivativeStateFromStorage(deriv_tm1_h);
    half  raw_zero_state      = half(dot(abs(deriv_tm1_h), half4(1.HF)) < half(1e-4f));
    half  decoded_zero_state  = half(dot(abs(deriv_tm1), half4(1.HF)) < half(1e-4f));
    half  uninitialized_state = max(raw_zero_state, decoded_zero_state);
    half4 ycocg_c             = RGBToYCoCgDerivativeState(LoadColourForDerivativeAtResolvedPixel(ref_coord));
    half4 ycocg_n             = RGBToYCoCgDerivativeState(LoadColourForDerivativeAtPixel(ref_coord + int32_t2(0, -1)));
    half4 ycocg_s             = RGBToYCoCgDerivativeState(LoadColourForDerivativeAtPixel(ref_coord + int32_t2(0, 1)));
    half4 ycocg_e             = RGBToYCoCgDerivativeState(LoadColourForDerivativeAtPixel(ref_coord + int32_t2(1, 0)));
    half4 ycocg_w             = RGBToYCoCgDerivativeState(LoadColourForDerivativeAtPixel(ref_coord + int32_t2(-1, 0)));
    half  d_center            = ComputeDerivativeDelta(ycocg_c, half4(deriv_tm1.xyz, 0.HF), delta_weight);
    half  d_n                 = ComputeDerivativeDelta(ycocg_c, ycocg_n, delta_weight);
    half  d_s                 = ComputeDerivativeDelta(ycocg_c, ycocg_s, delta_weight);
    half  d_e                 = ComputeDerivativeDelta(ycocg_c, ycocg_e, delta_weight);
    half  d_w                 = ComputeDerivativeDelta(ycocg_c, ycocg_w, delta_weight);
    half4 spatial_deltas      = half4(d_n, d_s, d_e, d_w);
    half  spatial_delta_sum   = dot(spatial_deltas, half4(1.HF));
    half  spatial_delta_max   = max(max(spatial_deltas.x, spatial_deltas.y), max(spatial_deltas.z, spatial_deltas.w));
    half  prev_instability    = deriv_tm1.w;
#if NSS_V1_MID_LOW_LUMA_DERIVATIVE
    int32_t2 temporal_input_step   = max(int32_t2(InvScale() + float2(0.5)), int32_t2(1));
    int32_t2 moire_input_step      = temporal_input_step;
    float2   moire_derivative_step = derivative_inv_dims;
    half4    ycocg_tn              = RGBToYCoCgDerivativeState(LoadColourForDerivativeAtPixel(ref_coord + int32_t2(0, -moire_input_step.y)));
    half4    ycocg_ts              = RGBToYCoCgDerivativeState(LoadColourForDerivativeAtPixel(ref_coord + int32_t2(0, moire_input_step.y)));
    half4    ycocg_te              = RGBToYCoCgDerivativeState(LoadColourForDerivativeAtPixel(ref_coord + int32_t2(moire_input_step.x, 0)));
    half4    ycocg_tw              = RGBToYCoCgDerivativeState(LoadColourForDerivativeAtPixel(ref_coord + int32_t2(-moire_input_step.x, 0)));
    half4    deriv_tm1_n           = DecodeDerivativeStateFromStorage(LoadDerivativeTm1(derivative_uv + float2(0.0, -moire_derivative_step.y)));
    half4    deriv_tm1_s           = DecodeDerivativeStateFromStorage(LoadDerivativeTm1(derivative_uv + float2(0.0, moire_derivative_step.y)));
    half4    deriv_tm1_e           = DecodeDerivativeStateFromStorage(LoadDerivativeTm1(derivative_uv + float2(moire_derivative_step.x, 0.0)));
    half4    deriv_tm1_w           = DecodeDerivativeStateFromStorage(LoadDerivativeTm1(derivative_uv + float2(-moire_derivative_step.x, 0.0)));
    half     d_tn                  = ComputeDerivativeDelta(ycocg_tn, half4(deriv_tm1_n.xyz, 0.HF), delta_weight);
    half     d_ts                  = ComputeDerivativeDelta(ycocg_ts, half4(deriv_tm1_s.xyz, 0.HF), delta_weight);
    half     d_te                  = ComputeDerivativeDelta(ycocg_te, half4(deriv_tm1_e.xyz, 0.HF), delta_weight);
    half     d_tw                  = ComputeDerivativeDelta(ycocg_tw, half4(deriv_tm1_w.xyz, 0.HF), delta_weight);
    half     r_tn                  = ComputeDerivativeDelta(ycocg_c, ycocg_tn, delta_weight);
    half     r_ts                  = ComputeDerivativeDelta(ycocg_c, ycocg_ts, delta_weight);
    half     r_te                  = ComputeDerivativeDelta(ycocg_c, ycocg_te, delta_weight);
    half     r_tw                  = ComputeDerivativeDelta(ycocg_c, ycocg_tw, delta_weight);
    half     temporal_moire_max    = max(max(d_center, d_tn), max(max(d_ts, d_te), d_tw));
    half     current_moire_range   = max(max(r_tn, r_ts), max(r_te, r_tw));
    half     flat_temporal_min     = min(min(d_center, d_tn), min(min(d_ts, d_te), d_tw));
#endif  // NSS_V1_MID_LOW_LUMA_DERIVATIVE

    half spatial_support       = max(spatial_delta_sum - spatial_delta_max, half(0.HF)) * (half(1.HF) / half(3.HF));
    half supported_instability = mix(d_center, spatial_support, spatial_support_blend) * spatial_support_scale;
#if NSS_V1_MID_LOW_LUMA_DERIVATIVE
    half moire_temporal_gate = saturate((temporal_moire_max - moire_temporal_floor) * rcp(moire_temporal_ceil - moire_temporal_floor));
    half moire_range_entry =
        saturate((current_moire_range - moire_range_floor) * rcp(moire_range_ceil - moire_range_floor)) * moire_temporal_gate * moire_range_scale;
    half flat_temporal_gate   = saturate((flat_temporal_min - flat_temporal_floor) * rcp(flat_temporal_ceil - flat_temporal_floor));
    half flat_range_gate      = 1.HF - saturate((current_moire_range - flat_range_floor) * rcp(flat_range_ceil - flat_range_floor));
    half flat_blue_bias       = (-0.75HF * ycocg_c.y) - (0.5HF * ycocg_c.z);
    half flat_blue_gate       = saturate((flat_blue_bias - flat_blue_floor) * rcp(flat_blue_ceil - flat_blue_floor));
    half flat_luma_gate       = saturate((ycocg_c.x - flat_luma_floor) * rcp(0.10HF)) * (1.HF - saturate((ycocg_c.x - flat_luma_ceil) * rcp(0.20HF)));
    half flat_rgb_b           = ycocg_c.x - (0.5HF * (ycocg_c.y + ycocg_c.z));
    half flat_rgb_b_gate      = saturate((flat_rgb_b - flat_rgb_b_floor) * rcp(0.10HF)) * (1.HF - saturate((flat_rgb_b - flat_rgb_b_ceil) * rcp(0.20HF)));
    half flat_surface_gate    = flat_range_gate * flat_blue_gate * flat_luma_gate * flat_rgb_b_gate;
    half flat_flicker_entry   = flat_temporal_gate * flat_surface_gate * flat_flicker_scale;
    half mid_low_direct_entry = max(moire_range_entry, flat_flicker_entry);
#endif  // NSS_V1_MID_LOW_LUMA_DERIVATIVE

    half recall_excursion = max(supported_instability - prev_instability, half(0.HF));
    half recall_score     = saturate((supported_instability - recall_floor) * rcp(recall_ceil - recall_floor));
    half excursion_score  = saturate((recall_excursion - excursion_floor) * rcp(excursion_ceil - excursion_floor));
    half mean_gate        = saturate((supported_instability - mean_gate_floor) * rcp(mean_gate_ceil - mean_gate_floor));
    half raw_entry        = sqrt(recall_score) * sqrt(excursion_score) * mean_gate;
#if NSS_V1_MID_LOW_LUMA_DERIVATIVE
    raw_entry = max(raw_entry, mid_low_direct_entry);
#endif  // NSS_V1_MID_LOW_LUMA_DERIVATIVE

    half sustain_heat    = saturate((prev_instability - sustain_hysteresis_floor) * rcp(sustain_hysteresis_ceil - sustain_hysteresis_floor));
    half sustain_support = mix(prev_instability, supported_instability, sustain_support_alpha);
    half sustain_floor   = mix(sustain_cold_floor, sustain_hot_floor, sustain_heat);
    half sustain_ceil    = mix(sustain_cold_ceil, sustain_hot_ceil, sustain_heat);
    half sustain_gate    = saturate((sustain_support - sustain_floor) * rcp(sustain_ceil - sustain_floor));
    sustain_gate *= sustain_gate;
    half hot_hold = saturate((prev_instability - hot_hold_floor) * rcp(hot_hold_ceil - hot_hold_floor));
    hot_hold *= hot_hold;
    half hot_hold_gate   = hot_hold * sustain_min_hot_hold;
    half carry_gate      = max(sustain_gate, hot_hold_gate);
    half raw_sustain     = prev_instability * carry_gate * sustain_strength;
    half raw_instability = max(raw_entry, raw_sustain);

    half decay_gate           = max(sustain_gate, sustain_heat * sustain_heat * decay_min_hot_gate);
    half fall_alpha           = mix(instability_fast_fall_alpha, instability_fall_alpha, decay_gate);
    half rise_support         = sqrt(recall_score * mean_gate);
    half rise_alpha           = mix(instability_rise_alpha_min, instability_rise_alpha_max, rise_support);
    half instability_alpha    = raw_instability > prev_instability ? rise_alpha : fall_alpha;
    half filtered_instability = mix(prev_instability, raw_instability, instability_alpha);

    half output_rise_alpha   = 0.75HF;
    half output_fall_alpha   = 0.80HF;
    half output_alpha        = filtered_instability > prev_instability ? output_rise_alpha : output_fall_alpha;
    half visible_instability = mix(prev_instability, filtered_instability, output_alpha);
#if NSS_V1_MID_LOW_LUMA_DERIVATIVE
    // The NSS v1 entry terms are intentionally aggressive, but exposing them as
    // an instantaneous max bypasses the history filter and creates visible
    // chatter. Slew them toward the current entry, capped by that entry, so this
    // cannot spatially grow the hot region.
    const half mid_low_entry_output_alpha = 0.25HF;
    half       mid_low_visible_entry      = mix(prev_instability, mid_low_direct_entry, mid_low_entry_output_alpha);
    mid_low_visible_entry                 = min(mid_low_visible_entry, mid_low_direct_entry);
    visible_instability                   = max(visible_instability, mid_low_visible_entry);
#endif  // NSS_V1_MID_LOW_LUMA_DERIVATIVE

    half4 derivative_state = half4(ycocg_c.xyz, filtered_instability);
    half  instability      = visible_instability;

    half disocclusion_binary = half(disocclusion_mask > derivative_dis_thresh);
    half reset_history       = max(disocclusion_binary, uninitialized_state);
    instability *= 1.HF - reset_history;

    half4 reset_state = half4(ycocg_c.xyz, 0.HF);
    instability_out   = instability;
    return EncodeDerivativeStateForStorage(mix(derivative_state, reset_state, reset_history));
}

#else

half4 EmptyDerivativeStateForStorage()
{
    return half4(0.HF);
}

half4 CalculateLumaDerivative(half3 unjittered_colour, half4 deriv_tm1, half disocclusion_mask, out half instability)
{
    //-------------------------------------------------------------------------
    // Temporal luma derivative:
    // 1) compute current |delta luma|
    // 2) threshold + clip + power curve
    // 3) accumulate with adaptive alpha
    // 4) zero derivative in disoccluded regions
    //-------------------------------------------------------------------------
    half deriv_max_pow_r     = rcp(kDerivMax * sqrt(kDerivMax));
    half luma_tm1            = deriv_tm1.y;
    half luma_derivative_tm1 = deriv_tm1.x;
    half luma_t              = Luminance(unjittered_colour);

    half luma_derivative_t = abs(luma_t - luma_tm1);
    half clipped           = min(luma_derivative_t, kDerivMax);
    clipped *= step(kDerivMin, luma_derivative_t);
    half curved = clipped * sqrt(clipped) * deriv_max_pow_r;

    half applied_d_alpha = mix(kDerivAlpha, kDerivAlpha * 0.1HF, clamp(luma_derivative_tm1, 0.HF, kDerivMax) * rcp(kDerivMax));
    half luma_derivative = mix(luma_derivative_tm1, curved, applied_d_alpha);

    luma_derivative *= step(disocclusion_mask, kDerivativeDisThresh);
    instability = luma_derivative;
    return half4(luma_derivative, luma_t, 0.HF, 0.HF);
}
#endif  // NSS_YCOCG_LUMA_DERIVATIVE

// ---------------------------------------------------------------------------
// Encode nearest-depth offsets
// ---------------------------------------------------------------------------

// Encode [-2,2]² into a single R8_UNORM byte (5 values per axis, 5×5 = 25 ≤ 32).
float EncodeNearestDepthCoordUNorm(int32_t2 nearest_offset)
{
    int32_t2 clamped = clamp(nearest_offset, int32_t2(-2), int32_t2(2));
    int32_t  code    = ((clamped.y + 2) << 3) | (clamped.x + 2);
    return float(code) / 255.0;
}

// ---------------------------------------------------------------------------
// using the SDK's existing UAV bindings.
// ---------------------------------------------------------------------------

#if defined(NSS_BIND_PREPROCESS_INPUT_TENSOR)
#if NSS_SUPPORT_TENSOR
// Write all 12 int8 tensor channels in a single tensorWriteARM call.
void WriteInputTensorPacked(int32_t2 coord, int8_t4 t_vec0, int8_t4 t_vec1, int8_t4 t_vec2)
{
    int8_t t0[12] = {t_vec0.x, t_vec0.y, t_vec0.z, t_vec0.w, t_vec1.x, t_vec1.y, t_vec1.z, t_vec1.w, t_vec2.x, t_vec2.y, t_vec2.z, t_vec2.w};
    tensorWriteARM(_PreprocessTensor, uint[](0, coord.y, coord.x, 0), t0);
}

void ReadInputTensorPacked(int32_t2 coord, out int8_t4 t_vec0, out int8_t4 t_vec1, out int8_t4 t_vec2)
{
    int8_t raw_vec0[4];
    int8_t raw_vec1[4];
    int8_t raw_vec2[4];
    tensorReadARM(_PreprocessTensor, uint[](0, uint(coord.y), uint(coord.x), 0), raw_vec0);
    tensorReadARM(_PreprocessTensor, uint[](0, uint(coord.y), uint(coord.x), 4), raw_vec1);
    tensorReadARM(_PreprocessTensor, uint[](0, uint(coord.y), uint(coord.x), 8), raw_vec2);
    t_vec0 = int8_t4(raw_vec0[0], raw_vec0[1], raw_vec0[2], raw_vec0[3]);
    t_vec1 = int8_t4(raw_vec1[0], raw_vec1[1], raw_vec1[2], raw_vec1[3]);
    t_vec2 = int8_t4(raw_vec2[0], raw_vec2[1], raw_vec2[2], raw_vec2[3]);
}
#else
// Tensor aliased as std430 SSBO — write via linear NHWC indexing.
void WriteInputTensorPacked(int32_t2 coord, int8_t4 t_vec0, int8_t4 t_vec1, int8_t4 t_vec2)
{
    uint32_t base                                 = (uint32_t(coord.y) * uint32_t(PaddedDims().x) + uint32_t(coord.x)) * 3u;
    rw_preprocessed_tensor_buffer.data[base + 0u] = t_vec0;
    rw_preprocessed_tensor_buffer.data[base + 1u] = t_vec1;
    rw_preprocessed_tensor_buffer.data[base + 2u] = t_vec2;
}

void ReadInputTensorPacked(int32_t2 coord, out int8_t4 t_vec0, out int8_t4 t_vec1, out int8_t4 t_vec2)
{
    uint32_t base = (uint32_t(coord.y) * uint32_t(PaddedDims().x) + uint32_t(coord.x)) * 3u;
    t_vec0        = rw_preprocessed_tensor_buffer.data[base + 0u];
    t_vec1        = rw_preprocessed_tensor_buffer.data[base + 1u];
    t_vec2        = rw_preprocessed_tensor_buffer.data[base + 2u];
}
#endif

// Network input layout (12 channels): history.rgb | colour.rgb | motion_detector | feedback.rgba | luma_deriv
void WriteToTensor(int32_t2 coord, half3 history, half3 colour, half motion_detector, half4 feedback, half luma_derivative)
{
    int8_t4 t_vec0 = Quantize(half4(history.rgb, colour.r), kPreprocessQuant);
    int8_t4 t_vec1 = Quantize(half4(colour.gb, motion_detector, feedback.r), kPreprocessQuant);
    int8_t4 t_vec2 = Quantize(half4(feedback.gba, luma_derivative), kPreprocessQuant);
    WriteInputTensorPacked(coord, t_vec0, t_vec1, t_vec2);
}

void ReadFromTensor(int32_t2 coord, out half3 history, out half3 colour, out half motion_detector, out half4 feedback, out half luma_derivative)
{
    int8_t4 t_vec0;
    int8_t4 t_vec1;
    int8_t4 t_vec2;
    ReadInputTensorPacked(coord, t_vec0, t_vec1, t_vec2);

    half4 decoded_vec0 = Dequantize(half4(half(t_vec0.x), half(t_vec0.y), half(t_vec0.z), half(t_vec0.w)), kPreprocessDequant);
    half4 decoded_vec1 = Dequantize(half4(half(t_vec1.x), half(t_vec1.y), half(t_vec1.z), half(t_vec1.w)), kPreprocessDequant);
    half4 decoded_vec2 = Dequantize(half4(half(t_vec2.x), half(t_vec2.y), half(t_vec2.z), half(t_vec2.w)), kPreprocessDequant);

    history         = decoded_vec0.xyz;
    colour          = half3(decoded_vec0.w, decoded_vec1.xy);
    motion_detector = decoded_vec1.z;
    feedback        = half4(decoded_vec1.w, decoded_vec2.xyz);
    luma_derivative = decoded_vec2.w;
}
#endif

#if defined(NSS_BIND_UAV_LUMA_DERIV)
void WriteLumaDerivative(int32_t2 pixel, half4 derivative)
{
    imageStore(rw_luma_deriv, pixel, derivative);
}
#elif defined(NSS_BIND_RENDER_TARGET_LUMA_DERIV)
void WriteLumaDerivative(int32_t2 pixel, half4 derivative)
{
    rw_luma_deriv = derivative;
}
#endif

#if defined(NSS_BIND_UAV_LUMA_DERIV) || defined(NSS_BIND_RENDER_TARGET_LUMA_DERIV)
void WriteLumaDerivativeOut(int32_t2 coord, half4 luma)
{
    WriteLumaDerivative(coord, luma);
}
#endif

#if defined(NSS_BIND_UAV_NEAREST_DEPTH_COORD) || defined(NSS_BIND_RENDER_TARGET_NEAREST_DEPTH_COORD)
void WriteNearestOffsetOut(int32_t2 coord, float4 encoded)
{
#if defined(NSS_BIND_UAV_NEAREST_DEPTH_COORD)
    imageStore(rw_nearest_depth_coord_out, coord, half4(encoded));
#else
    rw_nearest_depth_coord_out = encoded;
#endif
}
#endif

// ---------------------------------------------------------------------------
// Main preprocess entry point (v6 algorithm)
// ---------------------------------------------------------------------------
#if NSS_PREPROCESS
void Preprocess(int32_t2 tensor_input_pixel)
{
    int32_t2 padded_coord = tensor_input_pixel;
    //-------------------------------------------------------------------------
    // 1) Dispatch/padding guard (fragment viewport already matches PaddedDims())
    //-------------------------------------------------------------------------
#if defined(NSS_BIND_UAV_LUMA_DERIV) || defined(NSS_BIND_UAV_NEAREST_DEPTH_COORD)
    if (any(greaterThanEqual(padded_coord, PaddedDims())))
    {
        return;
    }
#endif

    int32_t2 process_dims  = GetProcessDims();
    int32_t2 process_coord = ReflectIndex(padded_coord, process_dims);
    float2   uv_pad        = (float2(padded_coord) + float2(0.5)) * InvPaddedDims();
    half     history_valid = NotHistoryReset();

    //-------------------------------------------------------------------------
    // 2) Half-resolution lane history and packed-offset output
    //-------------------------------------------------------------------------
#if NSS_PREPROCESS_HALF_RES_INPUT
    int32_t2 input_size       = InputDims();
    int32_t2 max_input_coord  = input_size - int32_t2(1);
    float2   inv_input_dims   = InvInputDims();
    int32_t2 base_input_coord = clamp(process_coord * int32_t2(2), int32_t2(0), max_input_coord);
    int32_t2 lane_input_00    = base_input_coord;
    int32_t2 lane_input_10    = min(base_input_coord + int32_t2(1, 0), max_input_coord);
    int32_t2 lane_input_01    = min(base_input_coord + int32_t2(0, 1), max_input_coord);
    int32_t2 lane_input_11    = min(base_input_coord + int32_t2(1, 1), max_input_coord);

    // Nine gathers cover all four overlapping 4x4 depth neighborhoods.
    float4  g00 = GatherDepthQuadTLBR(base_input_coord + int32_t2(-1, -1), inv_input_dims);
    float4  g10 = GatherDepthQuadTLBR(base_input_coord + int32_t2(+1, -1), inv_input_dims);
    float4  g01 = GatherDepthQuadTLBR(base_input_coord + int32_t2(-1, +1), inv_input_dims);
    float4  g11 = GatherDepthQuadTLBR(base_input_coord + int32_t2(+1, +1), inv_input_dims);
    float   lane_depth_unused;
    int32_t nibble_00 = FindNearestDepthNibble_4x4_FromQuads(lane_input_00, input_size, g00, g10, g01, g11, lane_depth_unused);

    float4  g20       = GatherDepthQuadTLBR(base_input_coord + int32_t2(+2, -1), inv_input_dims);
    float4  g21       = GatherDepthQuadTLBR(base_input_coord + int32_t2(+2, +1), inv_input_dims);
    float4  q00_10    = float4(g00.y, g10.x, g00.w, g10.z);
    float4  q01_10    = float4(g01.y, g11.x, g01.w, g11.z);
    int32_t nibble_10 = FindNearestDepthNibble_4x4_FromQuads(lane_input_10, input_size, q00_10, g20, q01_10, g21, lane_depth_unused);

    float4  g02       = GatherDepthQuadTLBR(base_input_coord + int32_t2(-1, +2), inv_input_dims);
    float4  g12       = GatherDepthQuadTLBR(base_input_coord + int32_t2(+1, +2), inv_input_dims);
    float4  q00_01    = float4(g00.z, g00.w, g01.x, g01.y);
    float4  q10_01    = float4(g10.z, g10.w, g11.x, g11.y);
    int32_t nibble_01 = FindNearestDepthNibble_4x4_FromQuads(lane_input_01, input_size, q00_01, q10_01, g02, g12, lane_depth_unused);

    float4  g22       = GatherDepthQuadTLBR(base_input_coord + int32_t2(+2, +2), inv_input_dims);
    float4  q00_11    = float4(g00.w, g10.z, g01.y, g11.x);
    float4  q10_11    = float4(g20.z, g20.w, g21.x, g21.y);
    float4  q01_11    = float4(g02.y, g12.x, g02.w, g12.z);
    int32_t nibble_11 = FindNearestDepthNibble_4x4_FromQuads(lane_input_11, input_size, q00_11, q10_11, q01_11, g22, lane_depth_unused);

    int32_t packed_quad_nibbles = nibble_00 | (nibble_10 << 4) | (nibble_01 << 8) | (nibble_11 << 12);
    float2  motion_00           = LoadMotionResolved(lane_input_00 + DecodeNearestDepthCoordNibble(nibble_00));
    float2  motion_10           = LoadMotionResolved(lane_input_10 + DecodeNearestDepthCoordNibble(nibble_10));
    float2  motion_01           = LoadMotionResolved(lane_input_01 + DecodeNearestDepthCoordNibble(nibble_01));
    float2  motion_11           = LoadMotionResolved(lane_input_11 + DecodeNearestDepthCoordNibble(nibble_11));
    float2  uv_00               = (float2(lane_input_00) + float2(0.5)) * inv_input_dims;
    float2  uv_10               = (float2(lane_input_10) + float2(0.5)) * inv_input_dims;
    float2  uv_01               = (float2(lane_input_01) + float2(0.5)) * inv_input_dims;
    float2  uv_11               = (float2(lane_input_11) + float2(0.5)) * inv_input_dims;
    float2  reproj_uv_00        = uv_00 + motion_00 * inv_input_dims;
    float2  reproj_uv_10        = uv_10 + motion_10 * inv_input_dims;
    float2  reproj_uv_01        = uv_01 + motion_01 * inv_input_dims;
    float2  reproj_uv_11        = uv_11 + motion_11 * inv_input_dims;

    int32_t2 ref_coord = ProcessCoordToInputCoord(process_coord);
    bool     ref_x1    = ref_coord.x != lane_input_00.x;
    bool     ref_y1    = ref_coord.y != lane_input_00.y;
    float2   uv        = ref_y1 ? (ref_x1 ? uv_11 : uv_01) : (ref_x1 ? uv_10 : uv_00);
    float2   motion    = ref_y1 ? (ref_x1 ? motion_11 : motion_01) : (ref_x1 ? motion_10 : motion_00);
    float2   reproj_uv = ref_y1 ? (ref_x1 ? reproj_uv_11 : reproj_uv_01) : (ref_x1 ? reproj_uv_10 : reproj_uv_00);
    if (any(notEqual(input_size & int32_t2(1), int32_t2(0))) && any(greaterThan(ref_coord, lane_input_11)))
    {
        // FP32 rounding can select the unmatched final input pixel at large odd sizes.
        float    reference_depth_unused;
        int32_t2 reference_offset;
        FindNearestDepth_4x4_FromPixel(ref_coord, input_size, reference_depth_unused, reference_offset);
        uv        = (float2(ref_coord) + float2(0.5)) * inv_input_dims;
        motion    = LoadMotion(ref_coord + reference_offset);
        reproj_uv = uv + motion * inv_input_dims;
    }
    float2 unjitter_uv         = uv - JitterOffset().xy * inv_input_dims;
    float2 reproj_pad_uv       = uv_pad + MotionToPaddedUvDelta(motion);
    float2 disocclusion_uv     = (float2(process_coord) + float2(0.5)) * InvOutputDims();
    half   disocclusion_mask   = half(textureLod(_DisocclusionMaskLQTex, disocclusion_uv, 0.0).r) * history_valid;
    half3  unjittered_colour_h = LoadColourUnjittered(unjitter_uv);
    half3  lr_warped_history_h =
        ((WarpHistory(reproj_uv_00) + WarpHistory(reproj_uv_10) + WarpHistory(reproj_uv_01) + WarpHistory(reproj_uv_11)) * 0.25HF) * half3(history_valid);
#else
    int32_t2 ref_coord         = ProcessCoordToInputCoord(process_coord);
    float2   uv                = (float2(ref_coord) + float2(0.5)) * InvInputDims();

    //-------------------------------------------------------------------------
    // 3) Depth dilation and nearest-coordinate selection
    //-------------------------------------------------------------------------
    float    depth_dilated  = 0.0;
    int32_t2 nearest_offset = int32_t2(0);
    FindNearestDepth_4x4(uv, depth_dilated, nearest_offset);

    //-------------------------------------------------------------------------
    // 4) Motion sampling and reprojection setup
    //-------------------------------------------------------------------------
    int32_t2 nearest_input_coord = clamp(ref_coord + nearest_offset, int32_t2(0), InputDims() - int32_t2(1));
    float2   motion              = LoadMotionResolved(nearest_input_coord);

    // Motion is backward direction in pixel space to match the expected upscaling convention.
    float2   reproj_uv      = uv + (motion * InvInputDims());
    float2   unjitter_uv    = uv - (JitterOffset().xy * InvInputDims());
    int32_t2 depth_coord    = InputCoordToDepthCoord(ref_coord);
    float2   reproj_270p_uv = ((float2(depth_coord) + float2(0.5)) * InvDepthTm1Size()) + (motion * InvInputDims());
    float2   reproj_pad_uv  = uv_pad + MotionToPaddedUvDelta(motion);

    //-------------------------------------------------------------------------
    // 5) Disocclusion
    //-------------------------------------------------------------------------
    half disocclusion_mask = half(ComputeDepthClipInt(reproj_270p_uv, depth_dilated, RenderSize(), DeviceToViewDepth())) * history_valid;

    //-------------------------------------------------------------------------
    // 6) Feature preparation for network input tensor
    //-------------------------------------------------------------------------
    half3  unjittered_colour_h    = LoadColourUnjittered(unjitter_uv);
    half3  lr_warped_history_h    = WarpHistory(reproj_uv) * half3(history_valid);
#endif  // NSS_PREPROCESS_HALF_RES_INPUT
    half4 deriv_tm1   = LoadDerivativeTm1(reproj_pad_uv) * half4(history_valid);
    half  instability = 0.HF;
#if NSS_YCOCG_LUMA_DERIVATIVE
    float2 derivative_uv       = reproj_uv;
    float2 derivative_inv_dims = InvInputDims();
#if NSS_PREPROCESS_HALF_RES_INPUT
    derivative_uv       = reproj_pad_uv;
    derivative_inv_dims = InvPaddedDims();
#endif  // NSS_PREPROCESS_HALF_RES_INPUT
    half4 luma = CalculateLumaDerivative(ref_coord, derivative_uv, derivative_inv_dims, deriv_tm1, disocclusion_mask, instability);
#else
    half4  luma                   = CalculateLumaDerivative(unjittered_colour_h, deriv_tm1, disocclusion_mask, instability);
#endif  // NSS_YCOCG_LUMA_DERIVATIVE
    instability *= history_valid;
    half4 feedback_h      = WarpFeedback(reproj_pad_uv, disocclusion_mask) * half4(history_valid);
    half  motion_detector = CalculateMotionDetector(motion, RenderSize());

    //-------------------------------------------------------------------------
    // 7) Write network tensor for padded domain
    //-------------------------------------------------------------------------
    WriteToTensor(padded_coord, lr_warped_history_h, unjittered_colour_h, motion_detector, feedback_h, instability);

    //-------------------------------------------------------------------------
    // 8) Write per-frame auxiliary outputs for non-padded region only
    //-------------------------------------------------------------------------
#if NSS_PACKED_NEAREST_OFFSET_QUAD
    float4 encoded_nearest_offset = float4(float(packed_quad_nibbles & 0xFF), float((packed_quad_nibbles >> 8) & 0xFF), 0.0, 255.0) / 255.0;
#else
    float4 encoded_nearest_offset = float4(EncodeNearestDepthCoordUNorm(nearest_offset), 0.0, 0.0, 1.0);
#endif

#if defined(NSS_BIND_UAV_LUMA_DERIV) || defined(NSS_BIND_UAV_NEAREST_DEPTH_COORD)
    if (any(greaterThanEqual(padded_coord, process_dims)))
    {
        WriteLumaDerivativeOut(padded_coord, EmptyDerivativeStateForStorage());
        return;
    }

    WriteLumaDerivativeOut(padded_coord, luma);

    WriteNearestOffsetOut(padded_coord, encoded_nearest_offset);
#else
    bool   is_padded              = any(greaterThanEqual(padded_coord, process_dims));
    WriteLumaDerivativeOut(padded_coord, is_padded ? EmptyDerivativeStateForStorage() : luma);
    WriteNearestOffsetOut(padded_coord, is_padded ? float4(0.0, 0.0, 0.0, 1.0) : encoded_nearest_offset);
#endif
}
#endif

#undef NSS_NEAREST_STEP
#undef NSS_PLANE_DEPTH

#endif  // GPU_NSS_PREPROCESS_H
