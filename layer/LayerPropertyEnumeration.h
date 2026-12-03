/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <vulkan/vulkan.h>

#include <cstring>

static inline VkResult EnumerateNGLayerProperties(const char* layerName, uint32_t* pPropertyCount, VkLayerProperties* pProperties)
{
    if (pProperties && pPropertyCount && *pPropertyCount == 0)
        return VK_INCOMPLETE;

    if (pPropertyCount)
        *pPropertyCount = 1;

    if (pProperties)
    {
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)  // 'strncpy': MSVC-only deprecation; usage here is bounded + explicitly null-terminated.
#endif
        std::strncpy(pProperties->layerName, layerName, sizeof(pProperties->layerName) - 1);
        pProperties->layerName[sizeof(pProperties->layerName) - 1] = '\0';
        std::strncpy(pProperties->description, "Arm Neural Graphics Vulkan layer", sizeof(pProperties->description) - 1);
        pProperties->description[sizeof(pProperties->description) - 1] = '\0';
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
        pProperties->implementationVersion = 1;
        pProperties->specVersion           = VK_API_VERSION_1_0;
    }

    return VK_SUCCESS;
}
