/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include "../ffx_api.hpp"
#include "ffx_api_layer.h"

namespace ffx
{
    template <>
    struct struct_type<ffxQueryDescLayerContextVK> : std::integral_constant<uint64_t, FFX_API_QUERY_DESC_TYPE_LAYER_CONTEXT_VK>
    {
    };

    struct QueryDescLayerContextVK : public InitHelper<ffxQueryDescLayerContextVK>
    {
    };

    template <>
    struct struct_type<ffxConfigureDescLayerPacingEnableVK> : std::integral_constant<uint64_t, FFX_API_CONFIGURE_DESC_TYPE_LAYER_PACING_ENABLE_VK>
    {
    };

    struct ConfigureDescLayerPacingEnableVK : public InitHelper<ffxConfigureDescLayerPacingEnableVK>
    {
    };

    template <>
    struct struct_type<ffxConfigureDescLayerQueueRolesVK> : std::integral_constant<uint64_t, FFX_API_CONFIGURE_DESC_TYPE_LAYER_QUEUE_ROLES_VK>
    {
    };

    struct ConfigureDescLayerQueueRolesVK : public InitHelper<ffxConfigureDescLayerQueueRolesVK>
    {
    };

    template <>
    struct struct_type<ffxConfigureDescLayerFrameGenerationVK> : std::integral_constant<uint64_t, FFX_API_CONFIGURE_DESC_TYPE_LAYER_FRAME_GENERATION_VK>
    {
    };

    struct ConfigureDescLayerFrameGenerationVK : public InitHelper<ffxConfigureDescLayerFrameGenerationVK>
    {
    };

    template <>
    struct struct_type<ffxConfigureDescLayerPacingModeVK> : std::integral_constant<uint64_t, FFX_API_CONFIGURE_DESC_TYPE_LAYER_PACING_MODE_VK>
    {
    };

    struct ConfigureDescLayerPacingModeVK : public InitHelper<ffxConfigureDescLayerPacingModeVK>
    {
        ConfigureDescLayerPacingModeVK()
        {
            this->framePacingMode = FFX_API_LAYER_PACING_MODE_FEEDBACK;
        }
    };

    template <>
    struct struct_type<ffxConfigureDescLayerTargetHzVK> : std::integral_constant<uint64_t, FFX_API_CONFIGURE_DESC_TYPE_LAYER_TARGET_HZ_VK>
    {
    };

    struct ConfigureDescLayerTargetHzVK : public InitHelper<ffxConfigureDescLayerTargetHzVK>
    {
    };

    template <>
    struct struct_type<ffxConfigureDescLayerInputVK> : std::integral_constant<uint64_t, FFX_API_CONFIGURE_DESC_TYPE_LAYER_INPUT_VK>
    {
    };

    struct ConfigureDescLayerInputVK : public InitHelper<ffxConfigureDescLayerInputVK>
    {
    };

    template <>
    struct struct_type<ffxQueryDescLayerStatusVK> : std::integral_constant<uint64_t, FFX_API_QUERY_DESC_TYPE_LAYER_STATUS_VK>
    {
    };

    struct QueryDescLayerStatusVK : public InitHelper<ffxQueryDescLayerStatusVK>
    {
    };

    template <>
    struct struct_type<ffxQueryDescLayerDirectOutputVK> : std::integral_constant<uint64_t, FFX_API_QUERY_DESC_TYPE_LAYER_DIRECT_OUTPUT_VK>
    {
    };

    struct QueryDescLayerDirectOutputVK : public InitHelper<ffxQueryDescLayerDirectOutputVK>
    {
    };
}  // namespace ffx
