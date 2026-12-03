/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdint.h>

#include <FidelityFX/host/ffx_frameinterpolation.h>
#include <FidelityFX/host/ffx_nss.h>
#include <FidelityFX/host/ffx_opticalflow.h>

constexpr uint32_t FFX_NSS_COMPUTE_STAGE_FLAGS = FFX_NSS_CONTEXT_FLAG_PRE_PROCESS_COMPUTE | FFX_NSS_CONTEXT_FLAG_POST_PROCESS_COMPUTE;

inline const char* ffxValidateNssComputeStages(uint32_t flags, bool computeEnabled)
{
    return !computeEnabled && (flags & FFX_NSS_COMPUTE_STAGE_FLAGS) ? "NSS compute stages require NSS_ENABLE_COMPUTE_JOB_STAGES=ON" : nullptr;
}

constexpr uint32_t ffxFrameInterpolationComputeStageFlags(bool debugViewEnabled)
{
    return debugViewEnabled ? FFX_FG_CONTEXT_FLAG_ALL_STAGES_COMPUTE : (FFX_FG_CONTEXT_FLAG_ALL_STAGES_COMPUTE & ~FFX_FG_CONTEXT_FLAG_DEBUG_VIEW_COMPUTE);
}

inline const char* ffxValidateFrameInterpolationComputeStages(uint32_t flags, bool computeEnabled, bool debugViewEnabled)
{
    if (!computeEnabled && (flags & ffxFrameInterpolationComputeStageFlags(debugViewEnabled)))
    {
        return "Frame Interpolation compute stages require FRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES=ON";
    }
    return nullptr;
}

inline const char* ffxValidateOpticalFlowComputeStages(uint32_t flags, bool computeEnabled)
{
    return !computeEnabled && (flags & FFX_OPTICALFLOW_ENABLE_MV_HINTS_COMPUTE)
               ? "Optical Flow compute MV hints require OPTICALFLOW_ENABLE_COMPUTE_JOB_STAGES=ON"
               : nullptr;
}
