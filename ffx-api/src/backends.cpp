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

#include "backends.h"

#ifdef FFX_BACKEND_VK
#include <FidelityFX/host/backends/vk/ffx_vk.h>
#include <ffx_api/vk/ffx_api_vk.h>
#include <FidelityFX/host/backends/vk/vk_wrapper.h>
#endif  // #ifdef FFX_BACKEND_VK

static constexpr const char* ffxLogComponentName()
{
    return "Backends";
}

ffxReturnCode_t ValidateBackendChain(const ffxCreateContextDescHeader* desc, bool backendAlreadyFound, const ffxCreateBackendVKDesc** outVkBackend)
{
    if (outVkBackend)
    {
        *outVkBackend = nullptr;
    }

    // Reject duplicate or conflicting recognized backends before initializing an interface or allocating scratch memory.
    bool anyBackendFound = backendAlreadyFound;
#ifdef FFX_BACKEND_VK
    bool vulkanBackendFound = backendAlreadyFound;
#endif
#ifdef FFX_UNIT_TEST
    bool testBackendFound = backendAlreadyFound;
#endif

    for (const auto* it = desc; it; it = it->pNext)
    {
        switch (it->type)
        {
#ifdef FFX_BACKEND_VK
        case FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK:
            if (vulkanBackendFound)
            {
                ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, "a Vulkan backend was provided more than once");
                return FFX_API_RETURN_ERROR;
            }
            if (anyBackendFound)
            {
                ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, "more than one backend descriptor was provided");
                return FFX_API_RETURN_ERROR;
            }
            vulkanBackendFound = true;
            anyBackendFound    = true;
            if (outVkBackend)
            {
                *outVkBackend = reinterpret_cast<const ffxCreateBackendVKDesc*>(it);
            }
            break;
#endif
#ifdef FFX_UNIT_TEST
        case FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_TEST:
            if (testBackendFound)
            {
                ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, "a test backend was provided more than once");
                return FFX_API_RETURN_ERROR;
            }
            if (anyBackendFound)
            {
                ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, "more than one backend descriptor was provided");
                return FFX_API_RETURN_ERROR;
            }
            testBackendFound = true;
            anyBackendFound  = true;
            break;
#endif
        default:
            break;
        }
    }

    return FFX_API_RETURN_OK;
}

ffxReturnCode_t CreateBackend(const ffxCreateContextDescHeader* desc, bool& backendFound, FfxInterface* iface, size_t contexts, Allocator& alloc)
{
    const ffxReturnCode_t chainResult = ValidateBackendChain(desc, backendFound);
    if (chainResult != FFX_API_RETURN_OK)
    {
        return chainResult;
    }

    for (const auto* it = desc->pNext; it; it = it->pNext)
    {
        switch (it->type)
        {
#ifdef FFX_BACKEND_VK
        case FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK:
        {
            const auto*     backendDesc   = reinterpret_cast<const ffxCreateBackendVKDesc*>(it);
            VkDeviceContext deviceContext = {backendDesc->vkDevice,
                                             backendDesc->vkPhysicalDevice,
                                             backendDesc->vkDeviceProcAddr,
                                             backendDesc->vkInstance,
                                             backendDesc->vkGetInstanceProcAddr};
            const bool      wrapper_init  = InitVulkanWrapper(deviceContext);
            if (!wrapper_init)
            {
                ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, "Vulkan wrapper initialization failed");
                return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
            }
            FfxDevice device            = ffxGetDeviceVK(&deviceContext);
            size_t    scratchBufferSize = ffxGetScratchMemorySizeVK(deviceContext, contexts);
            void*     scratchBuffer     = alloc.alloc(scratchBufferSize);
            if (!scratchBuffer)
            {
                ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, "failed to allocate the Vulkan backend scratch buffer");
                return FFX_API_RETURN_ERROR_MEMORY;
            }
            memset(scratchBuffer, 0, scratchBufferSize);
            FfxInterface       createdInterface{};
            const FfxErrorCode ifaceResult = ffxGetInterfaceVK(&createdInterface, device, scratchBuffer, scratchBufferSize, contexts);
            if (ifaceResult != FFX_OK)
            {
                alloc.dealloc(scratchBuffer, scratchBufferSize);
                ffxLogError(ifaceResult, "ffxGetInterfaceVK failed", "CreateBackend");
                return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
            }
            backendFound = true;
            *iface       = createdInterface;
            break;
        }
#endif  // FFX_BACKEND_VK
#ifdef FFX_UNIT_TEST
        case FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_TEST:
        {
            backendFound            = true;
            const auto* backendDesc = reinterpret_cast<const ffxCreateBackendTestDesc*>(it);
            *iface                  = backendDesc->backendInterface;
            break;
        }
#endif
        }
    }
    return FFX_API_RETURN_OK;
}

void* GetDevice(const ffxApiHeader* desc)
{
    for (const auto* it = desc; it; it = it->pNext)
    {
        switch (it->type)
        {
        case FFX_API_QUERY_DESC_TYPE_GET_VERSIONS:
        {
            return reinterpret_cast<const ffxQueryDescGetVersions*>(it)->device;
        }
#ifdef FFX_BACKEND_VK
        case FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK:
        {
            return reinterpret_cast<const ffxCreateBackendVKDesc*>(it)->vkDevice;
        }
#endif
        }
    }
    ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_INFO, "No device descriptor was provided; provider selection will use a null device.");
    return nullptr;
}

ffxReturnCode_t GetBackendPhysicalDeviceCapabilities(const ffxQueryDescHeader* header, FfxPhysicalDeviceCapabilities* outCapabilities)
{
    VERIFY(header != nullptr && outCapabilities != nullptr, FFX_API_RETURN_ERROR_PARAMETER);
    *outCapabilities = {};

    bool backendFound = false;
#ifdef FFX_BACKEND_VK
    const ffxQueryBackendVKPrerequisitesDesc* vkDesc = nullptr;
#endif

    for (const auto* it = header->pNext; it; it = it->pNext)
    {
        switch (it->type)
        {
#ifdef FFX_BACKEND_VK
        case FFX_API_QUERY_DESC_TYPE_BACKEND_VK_PREREQUISITES:
            if (backendFound)
            {
                ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, "more than one backend prerequisite descriptor was provided");
                return FFX_API_RETURN_ERROR;
            }
            backendFound = true;
            vkDesc       = reinterpret_cast<const ffxQueryBackendVKPrerequisitesDesc*>(it);
            break;
#endif
        default:
            break;
        }
    }

    VERIFY(backendFound, FFX_API_RETURN_ERROR_PARAMETER);

#ifdef FFX_BACKEND_VK
    if (vkDesc != nullptr)
    {
        VERIFY(vkDesc->vkInstance != VK_NULL_HANDLE && vkDesc->vkPhysicalDevice != VK_NULL_HANDLE && vkDesc->vkGetInstanceProcAddr != nullptr,
               FFX_API_RETURN_ERROR_PARAMETER);

        const VkPhysicalDeviceContext physCtx{
            vkDesc->vkPhysicalDevice,
            vkDesc->vkInstance,
            vkDesc->vkGetInstanceProcAddr,
            vkDesc->instanceApiVersion,
        };
        const FfxErrorCode probeErr = ffxGetPhysicalDeviceCapabilitiesVK(&physCtx, outCapabilities);
        if (probeErr != FFX_OK)
        {
            ffxLogError(probeErr, "ffxGetPhysicalDeviceCapabilitiesVK failed", "GetBackendPhysicalDeviceCapabilities");
            return (probeErr == FFX_ERROR_OUT_OF_MEMORY) ? FFX_API_RETURN_ERROR_MEMORY : FFX_API_RETURN_ERROR_RUNTIME_ERROR;
        }
        return FFX_API_RETURN_OK;
    }
#endif  // FFX_BACKEND_VK

    return FFX_API_RETURN_ERROR_PARAMETER;
}
