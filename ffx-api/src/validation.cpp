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

/*
 * SPDX-FileCopyrightText: Copyright 2025-2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "validation.h"

#ifdef FFX_BACKEND_VK
#include <ffx_api/vk/ffx_api_vk.h>
#endif  // #ifdef FFX_BACKEND_VK

#include <ffx_api/ffx_nss.h>
#include <ffx_api/ffx_upscale.h>
#include <ffx_api/ffx_framegeneration.h>

#include <algorithm>
#include <cstdio>
#include <utility>

#define MAP_ENUM_NAME(_value) \
    {                         \
        _value, #_value       \
    }

#ifdef FFXAPI_VALIDATION

static constexpr std::pair<uint64_t, const char*> EnumNameMap[]{
    MAP_ENUM_NAME(FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1),
    MAP_ENUM_NAME(FFX_API_CONFIGURE_DESC_TYPE_CAPTURE),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_CAPTURESTATUS),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_GET_VERSIONS),
    MAP_ENUM_NAME(FFX_API_DESC_TYPE_OVERRIDE_VERSION),
    MAP_ENUM_NAME(FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION),
    MAP_ENUM_NAME(FFX_API_CALLBACK_DESC_TYPE_FRAMEGENERATION_PRESENT),
    MAP_ENUM_NAME(FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION),
    MAP_ENUM_NAME(FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION_KEYVALUE),
    MAP_ENUM_NAME(FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION),
    MAP_ENUM_NAME(FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_FG_GPU_MEMORY_USAGE),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_FG_CPU_MEMORY_USAGE),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_FG_PREREQUISITES),
    MAP_ENUM_NAME(FFX_API_CREATE_CONTEXT_DESC_TYPE_NSS),
    MAP_ENUM_NAME(FFX_API_DISPATCH_DESC_TYPE_NSS),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_NSS_GETJITTEROFFSET),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_NSS_GETJITTERPHASECOUNT),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_NSS_GPU_MEMORY_USAGE),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_NSS_CPU_MEMORY_USAGE),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_NSS_PREREQUISITES),
    MAP_ENUM_NAME(FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE),
    MAP_ENUM_NAME(FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE),
    MAP_ENUM_NAME(FFX_API_DISPATCH_DESC_TYPE_UPSCALE),
    MAP_ENUM_NAME(FFX_API_DISPATCH_DESC_TYPE_UPSCALE_GENERATEREACTIVEMASK),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_UPSCALE_GETUPSCALERATIOFROMQUALITYMODE),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE),
#ifdef FFX_BACKEND_VK
    MAP_ENUM_NAME(FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_BACKEND_VK_PREREQUISITES),
    MAP_ENUM_NAME(FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK),
    MAP_ENUM_NAME(FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_MODE_VK),
    MAP_ENUM_NAME(FFX_API_CONFIGURE_DESC_TYPE_FGSWAPCHAIN_REGISTERUIRESOURCE_VK),
    MAP_ENUM_NAME(FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_VK),
    MAP_ENUM_NAME(FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_FUNCTIONS_VK),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_INTERPOLATIONCOMMANDLIST_VK),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_INTERPOLATIONTEXTURE_VK),
    MAP_ENUM_NAME(FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_VK),
#endif  // FFX_BACKEND_VK
};

static const char* GetEnumName(uint64_t value)
{
    for (const auto& entry : EnumNameMap)
    {
        if (entry.first == value)
        {
            return entry.second;
        }
    }
    return "INVALID_ENUM";
}

static void ReportExtensionWarning(ffxApiMessage callback, const ffxApiHeader* header, const ffxApiHeader* extension, const char* format)
{
    static constexpr size_t VALIDATION_MESSAGE_SIZE = 256;
    char                    message[VALIDATION_MESSAGE_SIZE];
    const int               length = std::snprintf(message, sizeof(message), format, GetEnumName(header->type), GetEnumName(extension->type));
    if (length < 0 || static_cast<size_t>(length) >= sizeof(message))
    {
        callback(FFX_API_MESSAGE_TYPE_WARNING, "extension validation warning could not be formatted");
        return;
    }
    callback(FFX_API_MESSAGE_TYPE_WARNING, message);
}

#endif

Validator& Validator::NoExtensions()
{
#ifdef FFXAPI_VALIDATION
    for (const auto* it = header->pNext; it; it = it->pNext)
    {
        ReportExtensionWarning(callback, header, it, "After header %s: ignoring unexpected extension %s");
    }
#endif
    return *this;
}

Validator& Validator::AcceptExtensions(std::initializer_list<uint64_t> extensionsOnce, std::initializer_list<uint64_t> extensionsMany)
{
#ifdef FFXAPI_VALIDATION
    for (const auto* it = header->pNext; it; it = it->pNext)
    {
        bool canHave = extensionsMany.end() != std::find(extensionsMany.begin(), extensionsMany.end(), it->type);
        if (!canHave)
        {
            const auto it_once = std::find(extensionsOnce.begin(), extensionsOnce.end(), it->type);
            if (it_once != extensionsOnce.end())
            {
                canHave = true;
                for (const auto* previous = header->pNext; previous != it; previous = previous->pNext)
                {
                    if (previous->type == it->type)
                    {
                        ReportExtensionWarning(callback, header, it, "After header %s: extension %s present more than once");
                        break;
                    }
                }
            }
        }
        if (!canHave)
        {
            ReportExtensionWarning(callback, header, it, "After header %s: ignoring unexpected extension %s");
        }
    }
#endif

    return *this;
}
