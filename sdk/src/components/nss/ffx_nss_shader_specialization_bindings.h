/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <FidelityFX/gpu/nss/ffx_nss_shader_specialization.h>
#include <FidelityFX/host/ffx_nss.h>
#include "../../shared/ffx_shader_specialization.h"
#include "ffx_nss_private.h"
#include <cstdint>
#include <utility>

static constexpr std::pair<std::uint32_t, std::uint32_t> NSS_SPECIALIZATION_BINDINGS[] = {
    {FFX_NSS_SPEC_ID_JITTER_MOTION_VECTORS, NSS_SHADER_PERMUTATION_JITTER_MOTION_VECTORS},
    {FFX_NSS_SPEC_ID_LDR_MODE, NSS_SHADER_PERMUTATION_LDR_MODE},
    {FFX_NSS_SPEC_ID_EXPOSURE_TEXTURE, NSS_SHADER_PERMUTATION_EXPOSURE_TEXTURE},
};

static_assert(hasUniqueShaderSpecializationIds(NSS_SPECIALIZATION_BINDINGS), "NSS specialization IDs must be unique");
