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
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "backends.h"
#include "ffx_provider.h"
#include <FidelityFX/host/ffx_error.h>
#include <FidelityFX/host/ffx_types.h>
#include <ffx_api/ffx_api.h>
#include <ffx_api/ffx_framegeneration.h>
#include <ffx_api/ffx_nss.h>

#include <cstddef>

static constexpr const char* ffxLogComponentName()
{
    return "API";
}

static bool IsExtensionChainValid(const ffxApiHeader* header)
{
    constexpr std::size_t maxChainLength = 64;
    std::size_t           count          = 0;
    bool                  versionSeen    = false;
    for (const auto* it = header; it; it = it->pNext)
    {
        if (++count > maxChainLength)
        {
            return false;
        }
        if (it->type == FFX_API_DESC_TYPE_OVERRIDE_VERSION)
        {
            if (versionSeen)
            {
                return false;
            }
            versionSeen = true;
        }
    }
    return true;
}

static uint64_t GetVersionOverride(const ffxApiHeader* header)
{
    for (auto it = header; it; it = it->pNext)
    {
        if (auto versionDesc = ffx::DynamicCast<ffxOverrideVersion>(it))
        {
            return versionDesc->versionId;
        }
    }
    ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_INFO, "No version override was provided; the default provider will be selected.");
    return 0;
}

FFX_API_ENTRY ffxReturnCode_t ffxCreateContext(ffxContext* context, ffxCreateContextDescHeader* desc, const ffxAllocationCallbacks* memCb)
{
    VERIFY(desc != nullptr, FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(context != nullptr, FFX_API_RETURN_ERROR_PARAMETER);

    *context = nullptr;

    VERIFY(IsExtensionChainValid(desc), FFX_API_RETURN_ERROR_PARAMETER);

    const ffxReturnCode_t backendResult = ValidateBackendChain(desc, false);
    if (backendResult != FFX_API_RETURN_OK)
    {
        return backendResult;
    }

    const ffxProvider* provider = GetffxProvider(desc->type, GetVersionOverride(desc), GetDevice(desc));
    VERIFY(provider != nullptr, FFX_API_RETURN_NO_PROVIDER);

    Allocator alloc{memCb};
    return provider->CreateContext(context, desc, alloc);
}

FFX_API_ENTRY ffxReturnCode_t ffxDestroyContext(ffxContext* context, const ffxAllocationCallbacks* memCb)
{
    VERIFY(context != nullptr, FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(*context != nullptr, FFX_API_RETURN_ERROR_PARAMETER);

    Allocator alloc{memCb};
    return GetAssociatedProvider(context)->DestroyContext(context, alloc);
}

FFX_API_ENTRY ffxReturnCode_t ffxConfigure(ffxContext* context, const ffxConfigureDescHeader* desc)
{
    VERIFY(desc != nullptr, FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(context != nullptr, FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(*context != nullptr, FFX_API_RETURN_ERROR_PARAMETER);

    if (!IsExtensionChainValid(desc))
    {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    return GetAssociatedProvider(context)->Configure(context, desc);
}

FFX_API_ENTRY ffxReturnCode_t ffxQuery(ffxContext* context, ffxQueryDescHeader* header)
{
    VERIFY(header != nullptr, FFX_API_RETURN_ERROR_PARAMETER);

    VERIFY(IsExtensionChainValid(header), FFX_API_RETURN_ERROR_PARAMETER);

    if (header->type == FFX_API_QUERY_DESC_TYPE_NSS_PREREQUISITES || header->type == FFX_API_QUERY_DESC_TYPE_FG_PREREQUISITES)
    {
        VERIFY(context == nullptr, FFX_API_RETURN_ERROR_PARAMETER);
    }

    if (context == nullptr)
    {
        if (header->type == FFX_API_QUERY_DESC_TYPE_CAPTURESTATUS)
            return FFX_API_RETURN_ERROR_PARAMETER;

        if (auto desc = ffx::DynamicCast<ffxQueryDescGetVersions>(header))
        {
            // if output count is zero or no other pointer passed, count providers only
            if (desc->outputCount && (*desc->outputCount == 0 || (!desc->versionIds && !desc->versionNames)))
            {
                *desc->outputCount = GetProviderCount(desc->createDescType, desc->device);
            }
            else if (desc->outputCount && *desc->outputCount > 0)
            {
                uint64_t capacity  = *desc->outputCount;
                *desc->outputCount = GetProviderVersions(desc->createDescType, desc->device, capacity, desc->versionIds, desc->versionNames);
            }
            return FFX_API_RETURN_OK;
        }
        else if (auto provider = GetffxProvider(header->type, GetVersionOverride(header), GetDevice(header)))
        {
            return provider->Query(nullptr, header);
        }
        else
        {
            ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, "provider lookup failed: no provider supports the requested structure type");
            return FFX_API_RETURN_NO_PROVIDER;
        }
    }

    VERIFY(*context != nullptr, FFX_API_RETURN_ERROR_PARAMETER);
    return GetAssociatedProvider(context)->Query(context, header);
}

FFX_API_ENTRY ffxReturnCode_t ffxDispatch(ffxContext* context, const ffxDispatchDescHeader* desc)
{
    VERIFY(desc != nullptr, FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(context != nullptr, FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(*context != nullptr, FFX_API_RETURN_ERROR_PARAMETER);

    if (!IsExtensionChainValid(desc))
    {
        return FFX_API_RETURN_ERROR_PARAMETER;
    }

    return GetAssociatedProvider(context)->Dispatch(context, desc);
}
