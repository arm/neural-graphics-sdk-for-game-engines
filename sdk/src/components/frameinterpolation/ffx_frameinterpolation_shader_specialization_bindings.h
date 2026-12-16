/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <FidelityFX/gpu/frameinterpolation/ffx_frameinterpolation_shader_specialization.h>
#include <FidelityFX/host/ffx_frameinterpolation.h>
#include "../../shared/ffx_shader_specialization.h"
#include "ffx_frameinterpolation_private.h"
#include <cstdint>
#include <utility>

static constexpr std::pair<std::uint32_t, std::uint32_t> FI_SPECIALIZATION_BINDINGS[] = {
    {FFX_FI_SPEC_ID_JITTER_MOTION_VECTORS, FRAMEINTERPOLATION_SHADER_PERMUTATION_JITTER_MOTION_VECTORS},
    {FFX_FI_SPEC_ID_HDR_ENABLED, FRAMEINTERPOLATION_SHADER_PERMUTATION_HDR_ENABLED},
    {FFX_FI_SPEC_ID_HDR_PQ_ENABLED, FRAMEINTERPOLATION_SHADER_PERMUTATION_HDR_PQ_ENABLED},
};

static_assert(hasUniqueShaderSpecializationIds(FI_SPECIALIZATION_BINDINGS), "Frame interpolation specialization IDs must be unique");
