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

/// @ingroup ffxFrameGeneration
#define FFX_API_EFFECT_ID_FRAMEGENERATION 0x00020000u

#if defined(__cplusplus)
extern "C" {
#endif

/// Compute flags for enabled Frame Interpolation stages require FRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES=ON.
/// The compute selector for an omitted debug view is ignored.
/// Other requests for unbuilt compute stages return FFX_API_RETURN_ERROR_PARAMETER.
/// @ingroup ffxFrameGeneration
enum FfxApiCreateContextFramegenerationFlags
{
    FFX_API_FG_CONTEXT_FLAG_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS =
        (1 << 0),  ///< A bit indicating if the motion vectors are rendered at display resolution.
    FFX_API_FG_CONTEXT_FLAG_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION =
        (1 << 1),                                              ///< Cancel sample-position jitter in backward motion; leave disabled for unjittered vectors.
    FFX_API_FG_CONTEXT_FLAG_ENABLE_DEPTH_INVERTED = (1 << 2),  ///< A bit indicating that the input depth buffer data provided is inverted [1..0].
    FFX_API_FG_CONTEXT_FLAG_ENABLE_DEPTH_INFINITE = (1 << 3),  ///< A bit indicating that the input depth buffer data provided is using an infinite far plane.
    FFX_API_FG_CONTEXT_FLAG_ENABLE_HIGH_DYNAMIC_RANGE =
        (1 << 4),  ///< A bit indicating if the input color data provided to all inputs is using a high-dynamic range.
    FFX_API_FG_CONTEXT_FLAG_WARP_COMPUTE =
        (1 << 5),  ///< A bit indicating that warp stages (MV TP1 + flow TM1) should run as compute jobs. When unset, fragment jobs are used.
    FFX_API_FG_CONTEXT_FLAG_FILL_HOLES_COMPUTE = (1 << 6),  ///< Use a compute job to fill holes in TM1. When unset, the fragment job is used.
    FFX_API_FG_CONTEXT_FLAG_PRE_PROCESS_COMPUTE =
        (1 << 7),  ///< A bit indicating that the pre-process stage should run as a compute job. When unset, the fragment job is used.
    FFX_API_FG_CONTEXT_FLAG_POSTPROCESS_COMPUTE =
        (1 << 8),  ///< A bit indicating that the postprocess stage should run as a compute job. When unset, the fragment job is used.
    FFX_API_FG_CONTEXT_FLAG_DEBUG_VIEW_COMPUTE = (1 << 9),  ///< Select compute debug view; ignored when debug view was not built.
    /// Select all Frame Interpolation compute stages; an omitted debug view is ignored.
    FFX_API_FG_CONTEXT_FLAG_ALL_STAGES_COMPUTE = FFX_API_FG_CONTEXT_FLAG_WARP_COMPUTE | FFX_API_FG_CONTEXT_FLAG_FILL_HOLES_COMPUTE |
                                                 FFX_API_FG_CONTEXT_FLAG_PRE_PROCESS_COMPUTE | FFX_API_FG_CONTEXT_FLAG_POSTPROCESS_COMPUTE |
                                                 FFX_API_FG_CONTEXT_FLAG_DEBUG_VIEW_COMPUTE,  ///< All selectable stages run as compute jobs.
    /// Select compute for enabled motion-vector hints. Requires OPTICALFLOW_ENABLE_COMPUTE_JOB_STAGES=ON
    /// even without ENABLE_MV_HINTS; the selector itself does not enable hints.
    FFX_API_FG_CONTEXT_FLAG_MV_HINTS_COMPUTE      = (1 << 11),
    FFX_API_FG_CONTEXT_FLAG_ENABLE_MV_HINTS       = (1 << 19),  ///< A bit indicating that optical flow motion vector hints are enabled
    FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH = (1 << 17),  ///< A bit indicating that the SDK manages the previous depth internally.
    FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR = (1 << 18),  ///< A bit indicating that the SDK manages the previous color internally.
    FFX_API_FG_CONTEXT_FLAG_DISABLE_16BIT =
        (1 << 20),  ///< Disable 16-bit Frame Interpolation shader permutations and use FP32. When unset, FP16 is used when supported.
};

/// @ingroup ffxFrameGeneration
enum FfxApiDispatchFramegenerationFlags
{
    /// Draw debug information into the generated output. If debug view was not built,
    /// this flag is ignored with one warning per context; normal frame generation continues.
    FFX_API_FG_DISPATCH_FLAG_DRAW_DEBUG_VIEW = (1 << 0),
    FFX_API_FG_DISPATCH_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY =
        (1 << 1),  ///< A bit indicating that the context should only run frame interpolation and not modify the swapchain.
    FFX_API_FG_DISPATCH_FLAG_ENABLE_DEBUG_CHECKING = (1 << 3),  ///< Enables verbose per-frame NFRU diagnostics. Required validation remains active when unset.
};

/// @ingroup ffxFrameGeneration
#define FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION 0x00020001u

/// @ingroup ffxFrameGeneration
struct ffxApiCreateContextDescFrameGeneration
{
    ffxCreateContextDescHeader header;
    uint32_t                   flags;  ///< A combination of zero or more values from FfxApiCreateContextFramegenerationFlags.
    struct FfxApiDimensions2D
                              displaySize;  ///< The resolution at which both rendered and generated frames will be displayed; dimensions must fit the signed 32-bit shader range.
    struct FfxApiDimensions2D renderSize;     ///< The maximum rendering resolution; dimensions must fit the signed 32-bit shader range.
    FfxApiFloat32x4x4 initialViewProjection;  ///< Initial unjittered ViewProjection matrix in column-major storage for column-vector math and Vulkan NDC.
    uint32_t          backBufferFormat;       ///< The surface format for the backbuffer. One of the values from FfxApiSurfaceFormat.
    ffxApiMessage     fpMessage;              ///< A pointer to a function that can receive messages from the runtime. May be null.
    struct FfxApiDimensions2D
        mvDepthSize;  ///< Shared input depth/motion-vector resolution. {0, 0} defaults to renderSize. Dimensions must fit the signed 32-bit shader range and have the same aspect ratio as renderSize. Recreate the context when this changes.
};

/// @ingroup ffxFrameGeneration
// NOLINTNEXTLINE(performance-enum-size): Preserve the public C API enum ABI.
enum FfxApiFrameGenerationColorEncoding
{
    FFX_API_FG_COLOR_ENCODING_LINEAR    = 0,
    FFX_API_FG_COLOR_ENCODING_PQ_ST2084 = 1,
};

/// @ingroup ffxFrameGeneration
#define FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HDR 0x0002000Au

/// Optional create-chain extension. Requires ENABLE_HIGH_DYNAMIC_RANGE.
/// Encoding is validated during creation; the descriptor is not retained.
/// This extension does not by itself enable HDR format conversion.
/// @ingroup ffxFrameGeneration
struct ffxApiCreateContextDescFrameGenerationHdr
{
    ffxCreateContextDescHeader header;
    uint32_t                   colorEncoding;       ///< LINEAR or full-range PQ_ST2084 with Rec.2020 primaries. Absent extension defaults to LINEAR.
    float                      referenceWhiteNits;  ///< Required finite positive reference white for PQ; e.g. 203.0. Ignored for LINEAR.
};

/// @ingroup ffxFrameGeneration
#define FFX_API_CALLBACK_DESC_TYPE_FRAMEGENERATION_PRESENT 0x00020005u

/// @ingroup ffxFrameGeneration
struct ffxApiCallbackDescFrameGenerationPresent
{
    ffxDispatchDescHeader header;
    void*                 device;                 ///< The device passed in (from a backend description) during context creation.
    void*                 commandList;            ///< A command list that will be executed before presentation.
    struct FfxApiResource currentBackBuffer;      ///< Backbuffer image either rendered or generated.
    struct FfxApiResource currentUI;              ///< UI image for composition if passed. Otherwise empty.
    struct FfxApiResource outputSwapChainBuffer;  ///< Output image that will be presented.
    bool                  isGeneratedFrame;       ///< true if this frame is generated, false if rendered.
    uint64_t
        frameID;  ///< Identifier used to select internal resources when async support is enabled. Must increment by exactly one (1) for each frame. Any non-exactly-one difference will reset the frame generation logic.
};

/// @ingroup ffxFrameGeneration
#define FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION 0x00020003u

/// @ingroup ffxFrameGeneration
struct ffxApiDispatchDescFrameGeneration
{
    ffxDispatchDescHeader header;
    void*                 commandList;         ///< The command list on which to register render commands.
    struct FfxApiResource presentColor;        ///< The current presentation color, this will be used as source data.
    struct FfxApiResource outputs[4];          ///< Destination targets (1 for each frame in numGeneratedFrames).
    uint32_t              numGeneratedFrames;  ///< The number of frames to generate from the passed in color target.
    bool                  reset;               ///< A boolean value which when set to true, indicates the camera has moved discontinuously.
    uint64_t
        frameID;  ///< Identifier used to select internal resources when async support is enabled. Must increment by exactly one (1) for each frame. Any non-exactly-one difference will reset the frame generation logic.
};

typedef ffxReturnCode_t (*FfxApiCallbackFrameGenerationPresentFunc)(struct ffxApiCallbackDescFrameGenerationPresent* params, void* pUserCtx);
typedef ffxReturnCode_t (*FfxApiDispatchFrameGenerationFunc)(struct ffxApiDispatchDescFrameGeneration* params, void* pUserCtx);

/// @ingroup ffxFrameGeneration
#define FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION 0x00020002u

/// @ingroup ffxFrameGeneration
struct ffxApiConfigureDescFrameGeneration
{
    ffxConfigureDescHeader                   header;
    void*                                    swapChain;                           ///< The swapchain to use with frame generation.
    FfxApiCallbackFrameGenerationPresentFunc presentCallback;                     ///< A UI composition callback to call when finalizing the frame image.
    void*                                    presentCallbackUserContext;          ///< A pointer to be passed to the UI composition callback.
    FfxApiDispatchFrameGenerationFunc        frameGenerationCallback;             ///< The frame generation callback to use to generate a frame.
    void*                                    frameGenerationCallbackUserContext;  ///< A pointer to be passed to the frame generation callback.
    bool                                     frameGenerationEnabled;  ///< Sets the state of frame generation. Set to false to disable frame generation.
    bool     allowAsyncWorkloads;   ///< Sets the state of async workloads. Set to true to enable generation work on async compute.
    uint32_t flags;                 ///< Zero or combination of flags from FfxApiDispatchFrameGenerationFlags.
    bool     onlyPresentGenerated;  ///< Set to true to only present generated frames.
    uint64_t
        frameID;  ///< Identifier used to select internal resources when async support is enabled. Must increment by exactly one (1) for each frame. Any non-exactly-one difference will reset the frame generation logic.
};

/// @ingroup ffxFrameGeneration
#define FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE 0x00020004u

/// @ingroup ffxFrameGeneration
struct ffxApiDispatchDescFrameGenerationPrepare
{
    ffxDispatchDescHeader header;
    uint64_t
                               frameID;  ///< Identifier used to select internal resources when async support is enabled. Must increment by exactly one (1) for each frame. Any non-exactly-one difference will reset the frame generation logic. Only one prepared frame may be pending per context; dispatch it before preparing another frame.
    void*                      commandList;   ///< A command list to record frame generation commands into.
    struct FfxApiFloatCoords2D jitterOffset;  ///< Sample-position offset in renderSize pixels, matching the upscaler for this frameID; not raster displacement.
    struct FfxApiFloatCoords2D
          motionVectorScale;  ///< Converts stored motion to mvDepthSize pixel offsets (displaySize pixels when the display-resolution motion-vector flag is set).
    float mvSimilarityThreshold;  ///< Motion-vector similarity threshold (epsilon) used by dynamic-mask classification. <= 0 falls back to the default (0.25).
    float mvSimilarityNoiseThreshold;     ///< Motion-vector noise threshold (tau) used by dynamic-mask classification. <= 0 falls back to the default (0.125).
    float mvSimilarityRelativeThreshold;  ///< Relative motion-vector threshold; <= 0 uses 0.002, while NaN and infinities are rejected.

    float                 frameTimeDelta;           ///< Time elapsed in milliseconds since the last frame.
    float                 cameraNear;               ///< The distance to the near plane of the camera.
    float                 cameraFar;                ///< The distance to the far plane of the camera. This is used only used in case of non infinite depth.
    float                 cameraFovAngleVertical;   ///< The camera angle field of view in the vertical direction (expressed in radians).
    float                 viewSpaceToMetersFactor;  ///< The scale factor to convert view space units to meters
    struct FfxApiResource depth;                    ///< The depth buffer data
    struct FfxApiResource motionVectors;            ///< The motion vector data
    struct FfxApiResource
        depthTm1;  ///< The depth buffer data from the previous frame. Required when FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH is not set and the SDK is not downsampling all inputs; ignored otherwise.
    struct FfxApiResource
        colorTm1;  ///< The rendered output from the previous frame. Required when FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR is not set; ignored otherwise.

    FfxApiFloat32x4x4 viewProjection;  ///< This frame's unjittered ViewProjection matrix in column-major storage for column-vector math and Vulkan NDC.
};

/// @ingroup ffxFrameGeneration
#define FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_HDR 0x0002000Bu

/// Optional prepare-chain extension. Requires ENABLE_HIGH_DYNAMIC_RANGE.
/// The scalar is copied for the root prepare's frameID, not retained by pointer.
/// @ingroup ffxFrameGeneration
struct ffxApiDispatchDescFrameGenerationPrepareHdr
{
    ffxDispatchDescHeader header;
    float                 exposure;  ///< NSS positive linear multiplier, not EV. Missing/non-positive values use exp(2) with a warning.
};

/// @ingroup ffxFrameGeneration
#define FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION_KEYVALUE 0x00020006u

/// @ingroup ffxFrameGeneration
struct ffxApiConfigureDescFrameGenerationKeyValue
{
    ffxConfigureDescHeader header;
    uint64_t               key;  ///< Configuration key, member of the FfxApiConfigureFrameGenerationKey enumeration.
    uint64_t               u64;  ///< Integer value or enum value to set.
    void*                  ptr;  ///< Pointer to set or pointer to value to set.
};

/// @ingroup ffxFrameGeneration
#define FFX_API_QUERY_DESC_TYPE_FG_GPU_MEMORY_USAGE 0x00020008u

/// @ingroup ffxFrameGeneration
struct ffxApiQueryDescFrameGenerationGetGPUMemoryUsage
{
    ffxQueryDescHeader              header;
    struct FfxApiEffectMemoryUsage* gpuMemoryUsageFrameGeneration;
};

/// @ingroup ffxFrameGeneration
#define FFX_API_QUERY_DESC_TYPE_FG_CPU_MEMORY_USAGE 0x00020009u

/// Queries current and peak CPU heap memory owned by a Frame Generation context.
/// Returns <c>FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE</c> when the SDK is built
/// with <c>FFX_ENABLE_CPU_HEAP_TRACKING=OFF</c>.
/// @ingroup ffxFrameGeneration
struct ffxApiQueryDescFrameGenerationGetCPUMemoryUsage
{
    ffxQueryDescHeader                 header;
    struct FfxApiEffectCpuMemoryUsage* cpuMemoryUsageFrameGeneration;
};

/// @ingroup ffxFrameGeneration
#define FFX_API_QUERY_DESC_TYPE_FG_PREREQUISITES 0x0002000Cu

/// Context-independent NFRU baseline prerequisite query; pass with <c>context == NULL</c> (non-null returns <c>FFX_API_RETURN_ERROR_PARAMETER</c>)
/// and a single backend prerequisite descriptor in <c>header.pNext</c>.
/// <c>pOutResult</c> must be non-null; descriptors and handles are not retained, and concurrent calls are thread-safe.
/// @ingroup ffxFrameGeneration
typedef struct ffxApiQueryDescFrameGenerationPrerequisites
{
    ffxQueryDescHeader        header;      ///< Header descriptor, use type FFX_API_QUERY_DESC_TYPE_FG_PREREQUISITES.
    FfxApiPrerequisiteResult* pOutResult;  ///< Non-null output storage for prerequisite support status and reason flags.
} ffxApiQueryDescFrameGenerationPrerequisites;

#if defined(__cplusplus)
}  // extern "C"
#endif
