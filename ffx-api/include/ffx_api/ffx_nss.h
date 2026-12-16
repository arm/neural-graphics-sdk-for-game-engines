// This file is part of the FidelityFX SDK.
//
// Copyright (C) 2024 Advanced Micro Devices, Inc.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions :
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.
//
/*
 * SPDX-FileCopyrightText: Copyright 2025-2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once
#include "ffx_api.h"
#include "ffx_api_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/// @ingroup ffxNss
enum FfxApiNssShaderQualityMode
{
    FFX_API_NSS_SHADER_QUALITY_MODE_QUALITY     = 0,  ///< Perform upscaling with a shader quality mode of 'Quality'
    FFX_API_NSS_SHADER_QUALITY_MODE_BALANCED    = 1,  ///< Perform upscaling with a shader quality mode of 'Balance'
    FFX_API_NSS_SHADER_QUALITY_MODE_PERFORMANCE = 2,  ///< Perform upscaling with a shader quality mode of 'Performance'
};

/// Either compute flag requires NSS_ENABLE_COMPUTE_JOB_STAGES=ON. Context creation
/// returns FFX_API_RETURN_ERROR_PARAMETER if a requested compute stage was not built.
/// @ingroup ffxNss
enum FfxApiCreateContextNssFlags
{
    FFX_API_NSS_CONTEXT_FLAG_QUANTIZED = (1 << 0),  ///< Use a quantized data graph. Resources will be quantized to 8 bits.
    FFX_API_NSS_CONTEXT_FLAG_LOW_DYNAMIC_RANGE =
        (1 << 1),  ///< A bit indicating that input and output color use the experimental LDR [0, 1] path. When unset, the recommended HDR path is used.
    FFX_API_NSS_CONTEXT_FLAG_DEPTH_INVERTED   = (1 << 2),  ///< A bit indicating that the input depth buffer data provided is inverted [1..0].
    FFX_API_NSS_CONTEXT_FLAG_DEPTH_INFINITE   = (1 << 3),  ///< A bit indicating that the input depth buffer data provided is using an infinite far plane.
    FFX_API_NSS_CONTEXT_FLAG_RESAMPLE_BICUBIC = (1 << 4),  ///< A bit indicating sample using Bicubic filtering
    /// Disable 16-bit resources and force FP32. When unset, FP16 is selected on hardware that supports it.
    /// On Vulkan, the caller must enable the required device features before context creation.
    FFX_API_NSS_CONTEXT_FLAG_DISABLE_16BIT = (1 << 5),
    FFX_API_NSS_CONTEXT_FLAG_MANAGE_HISTORY =
        (1 << 6),  ///< A bit indicating that the SDK manages the history textures internally. When not set the user must supply outputTm1 each dispatch.
    FFX_API_NSS_CONTEXT_FLAG_PRE_PROCESS_COMPUTE =
        (1 << 7),  ///< A bit indicating that the pre-process shader should run as a compute job. When unset, the fragment path is used.
    FFX_API_NSS_CONTEXT_FLAG_POST_PROCESS_COMPUTE =
        (1 << 8),  ///< A bit indicating that the post-process shader should run as a compute job. When unset, the fragment path is used.
    FFX_API_NSS_CONTEXT_FLAG_EXPOSURE_TEXTURE =
        (1
         << 9),  ///< A bit indicating that the exposure value should be read from the <c><i>exposureTexture</i></c> resource instead of the scalar <c><i>exposure</i></c>. The caller must supply <c><i>exposureTexture</i></c> each dispatch.
    FFX_API_NSS_CONTEXT_FLAG_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION =
        (1 << 10),  ///< Input motion vectors include camera jitter. Leave unset for de-jittered motion vectors.
    FFX_API_NSS_CONTEXT_FLAG_COMPACT_INPUTS =
        (1 << 11),  ///< Opt into fused fragment preparation/scatter for Balanced/Performance. Requires fragmentStoresAndAtomics and RG16F motion.
};

/// @ingroup ffxNss
enum FfxApiDispatchNssFlags
{
    FFX_API_NSS_DISPATCH_FLAG_ENABLE_DEBUG_CHECKING = (1 << 0),  ///< Enables verbose dispatch diagnostics; required validation remains active when unset.
    /// Write intermediate results to debugViews. Requires NSS_ENABLE_DEBUG_VIEW=ON;
    /// ffxDispatch returns FFX_API_RETURN_ERROR_PARAMETER if debug view was not built.
    FFX_API_NSS_DISPATCH_FLAG_DRAW_DEBUG_VIEW = (1 << 1),
};

/// @ingroup ffxNss
#define FFX_API_EFFECT_ID_NSS 0x000F0000u  ///< 0x000F0000u - chosen to avoid conflicts with the Upscale api - which is 0x00010000u

#define FFX_API_CREATE_CONTEXT_DESC_TYPE_NSS 0x000F0000u  ///< header type for <c><i>ffxApiCreateContextDescNss</i></c>.
/// <c>fpMessage</c> is synchronous, unfiltered by <c>FFX_SDK_LOG_LEVEL</c>, and retained until context destruction.
/// Its message is valid only during the call; callbacks must not throw or re-enter NSS.
/// Calls using the same context must be externally serialized.
/// Debug builds report unexpected create extensions and unexpected context-bound query extensions through this callback.
/// Descriptor chains are validated in all builds; see <c>ffxApiHeader</c> for the limits and return codes.
/// @ingroup ffxNss
struct ffxApiCreateContextDescNss
{
    ffxCreateContextDescHeader header;
    uint32_t                   flags;           ///< Zero or a combination of values from FfxApiCreateContextNssFlags.
    struct FfxApiDimensions2D  maxRenderSize;   ///< The maximum size that rendering will be performed at.
    struct FfxApiDimensions2D  maxUpscaleSize;  ///< The size of the presentation resolution targeted by the upscaling process.

    ffxApiMessage              fpMessage;    ///< A pointer to a function that can receive messages from the runtime. May be null.
    FfxApiNssShaderQualityMode qualityMode;  ///< The desired quality mode for the upscaling process.
};

/// @ingroup ffxNss
#define FFX_API_DISPATCH_DESC_TYPE_NSS 0x000F0001u  ///< header type for <c><i>ffxApiDispatchDescNss</i></c>.
/// @ingroup ffxNss
struct ffxApiDispatchDescNss
{
    ffxDispatchDescHeader header;
    void*                 commandList;  ///< Command list to record upscaling rendering commands into.

    struct FfxApiResource color;  ///< A <c><i>FfxResource</i></c> containing the color buffer for the current frame (at render resolution).
    struct FfxApiResource depth;  ///< A <c><i>FfxResource</i></c> containing 32bit depth values for the current frame (at render resolution).
    struct FfxApiResource
                          motionVectors;  ///< A <c><i>FfxResource</i></c> containing 2-dimensional motion vectors (at render resolution if <c><i>FFX_NSS_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS</i></c> is not set).
    struct FfxApiResource output;  ///< A <c><i>FfxResource</i></c> containing the output color buffer for the current frame (at presentation resolution).
    struct FfxApiResource
        outputTm1;  ///< A <c><i>FfxResource</i></c> containing the output color buffer for the previous frame (at presentation resolution). Ignored when FFX_API_NSS_CONTEXT_FLAG_MANAGE_HISTORY is set; required otherwise. The caller is responsible for ping-ponging: pass frame N's output as frame N+1's outputTm1.

    struct FfxApiFloatCoords2D jitterOffset;            ///< Render-pixel sample-position offset, opposite to the rasterized image displacement.
    struct FfxApiDimensions2D  upscaleSize;             ///< The resolution that was used for rendering the output resources.
    struct FfxApiDimensions2D  renderSize;              ///< The resolution that was used for rendering the input resources.
    float                      cameraNear;              ///< The distance to the near plane of the camera.
    float                      cameraFar;               ///< The distance to the far plane of the camera.
    float                      cameraFovAngleVertical;  ///< The camera angle field of view in the vertical direction (expressed in radians).

    float exposure;  ///< The exposure value. Used when FFX_API_NSS_CONTEXT_FLAG_EXPOSURE_TEXTURE is not set.
    struct FfxApiResource
                               exposureTexture;  ///< Optional <c><i>FfxResource</i></c> containing a 1x1 exposure value (read from texel 0,0 .x). Required when FFX_API_NSS_CONTEXT_FLAG_EXPOSURE_TEXTURE is set; ignored otherwise.
    struct FfxApiFloatCoords2D motionVectorScale;  ///< The scale applied to the motion vectors.

    float                 frameTimeDelta;  ///< The time elapsed since the last frame (expressed in milliseconds).
    bool                  reset;           ///< A boolean value which when set to true, indicates the camera has moved discontinuously.
    uint32_t              flags;           ///< A combination of <c><i>FfxApiDispatchNssFlags</i></c>.
    struct FfxApiResource debugViews;      ///< Output resource for debug views. Required when FFX_API_NSS_DISPATCH_FLAG_DRAW_DEBUG_VIEW is set.
    uint32_t              debugViewMode;   ///< Debug view display mode. 0 = all tiles (4x4 grid); 1-16 = single tile fullscreen.
};

/// @ingroup ffxNss
#define FFX_API_QUERY_DESC_TYPE_NSS_GETJITTERPHASECOUNT 0x000F0004u  ///< header type for <c><i>ffxApiQueryDescNssGetJitterPhaseCount</i></c>.
/// @ingroup ffxNss
struct ffxApiQueryDescNssGetJitterPhaseCount
{
    ffxQueryDescHeader header;
    uint32_t           renderWidth;   ///< The render resolution width.
    uint32_t           displayWidth;  ///< The output resolution width.
    int32_t*
        pOutPhaseCount;  ///< A pointer to a <c>int32_t</c> which will hold the jitter phase count for the scaling factor between <c><i>renderWidth</i></c> and <c><i>displayWidth</i></c>.
};

/// @ingroup ffxNss
#define FFX_API_QUERY_DESC_TYPE_NSS_GETJITTEROFFSET 0x000F0005u  ///< header type for <c><i>ffxApiQueryDescNssGetJitterOffset</i></c>.
/// @ingroup ffxNss
struct ffxApiQueryDescNssGetJitterOffset
{
    ffxQueryDescHeader header;
    int32_t            index;       ///< The index within the jitter sequence.
    int32_t            phaseCount;  ///< The length of jitter phase. See <c><i>ffxApiQueryDescNssGetJitterPhaseCount</i></c>.
    float*             pOutX;       ///< A pointer to a <c>float</c> which will contain the subpixel jitter offset for the x dimension.
    float*             pOutY;       ///< A pointer to a <c>float</c> which will contain the subpixel jitter offset for the y dimension.
};

/// @ingroup ffxNss
#define FFX_API_QUERY_DESC_TYPE_NSS_GPU_MEMORY_USAGE 0x000F0007u

/// @ingroup ffxNss
struct ffxApiQueryDescNssGetGPUMemoryUsage
{
    ffxQueryDescHeader              header;
    struct FfxApiEffectMemoryUsage* gpuMemoryUsageNss;
};

/// @ingroup ffxNss
#define FFX_API_QUERY_DESC_TYPE_NSS_CPU_MEMORY_USAGE 0x000F0008u

/// Queries current and peak CPU heap memory owned by an NSS context.
/// Returns <c>FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE</c> when the SDK is built
/// with <c>FFX_ENABLE_CPU_HEAP_TRACKING=OFF</c>.
/// @ingroup ffxNss
struct ffxApiQueryDescNssGetCPUMemoryUsage
{
    ffxQueryDescHeader                 header;
    struct FfxApiEffectCpuMemoryUsage* cpuMemoryUsageNss;
};

/// @ingroup ffxNss
#define FFX_API_QUERY_DESC_TYPE_NSS_PREREQUISITES 0x000F0009u

/// Context-independent NSS baseline prerequisite query; pass with <c>context == NULL</c> (non-null returns <c>FFX_API_RETURN_ERROR_PARAMETER</c>)
/// and a single backend prerequisite descriptor in <c>header.pNext</c>.
/// <c>pOutResult</c> must be non-null; descriptors and handles are not retained, and concurrent calls are thread-safe.
/// @ingroup ffxNss
typedef struct ffxApiQueryDescNssPrerequisites
{
    ffxQueryDescHeader        header;      ///< Header descriptor, use type FFX_API_QUERY_DESC_TYPE_NSS_PREREQUISITES.
    FfxApiPrerequisiteResult* pOutResult;  ///< Non-null output storage for prerequisite support status and reason flags.
} ffxApiQueryDescNssPrerequisites;

#ifdef __cplusplus
}
#endif
