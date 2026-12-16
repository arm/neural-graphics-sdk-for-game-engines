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

#include "ffx_provider_framegenerationswapchain_vk.h"
#include "../backends.h"
#include <FidelityFX/host/backends/vk/ffx_vk.h>
#include <ffx_api/ffx_framegeneration.hpp>
#include <ffx_api/vk/ffx_api_vk.hpp>
#include <FidelityFX/host/backends/vk/vk_wrapper.h>

#include <memory>
#include <new>
#include <stdlib.h>

static constexpr const char* ffxLogComponentName()
{
    return "FISwapchain";
}

struct InternalFgScContext
{
    InternalContextHeader            header;
    VkFrameInterpolationInfoFFX      frameInterpolationInfo;
    VkSwapchainKHR                   fiSwapChain;
    FfxSwapchainReplacementFunctions replacementFunctions;
};

//////////////////////////////////////////////
/// Vulkan FFX API overridden functions
//////////////////////////////////////////////

VkResult vkCreateSwapchainFFXAPI(
    VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain, void* pContext)
{
    if (pCreateInfo == nullptr || pContext == nullptr)
        return VK_ERROR_INITIALIZATION_FAILED;

    InternalFgScContext* internal_context = reinterpret_cast<InternalFgScContext*>(pContext);

    if (internal_context->fiSwapChain != VK_NULL_HANDLE)
        return VK_ERROR_INITIALIZATION_FAILED;

    VkResult result = VK_ERROR_INITIALIZATION_FAILED;
    if (internal_context != nullptr && internal_context->replacementFunctions.createSwapchainFFX != nullptr)
    {
        result = internal_context->replacementFunctions.createSwapchainFFX(
            device, pCreateInfo, pAllocator, &internal_context->fiSwapChain, &internal_context->frameInterpolationInfo);
    }

    if (result == VK_SUCCESS)
        *pSwapchain = reinterpret_cast<VkSwapchainKHR>(internal_context->fiSwapChain);

    return result;
}

void vkDestroySwapchainFFXAPI(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator, void* pContext)
{
    if (swapchain != VK_NULL_HANDLE)
    {
        InternalFgScContext* internal_context = reinterpret_cast<InternalFgScContext*>(pContext);
        if (internal_context == nullptr)
            return;

        if (swapchain != internal_context->fiSwapChain)
            return;

        if (internal_context->replacementFunctions.destroySwapchainKHR != nullptr)
        {
            internal_context->replacementFunctions.destroySwapchainKHR(device, internal_context->fiSwapChain, pAllocator);
            internal_context->fiSwapChain = VK_NULL_HANDLE;
        }
    }
}

///////////////////////////////////////////////////////////////
/// ffxProvider_FrameGenerationSwapChain_VK implementation
///////////////////////////////////////////////////////////////

bool ffxProvider_FrameGenerationSwapChain_VK::CanProvide(uint64_t type) const
{
    return (type & FFX_API_EFFECT_MASK) == FFX_API_EFFECT_ID_FGSC_VK;
}

uint64_t ffxProvider_FrameGenerationSwapChain_VK::GetId() const
{
    // FG SwapChain VK, version 1.0.0
    return 0xF65D'564B'01'000'000ull;
}

const char* ffxProvider_FrameGenerationSwapChain_VK::GetVersionName() const
{
    return "1.0";
}

inline VkQueueInfoFFX convertQueueInfo(VkQueueInfoFFXAPI queueInfo)
{
    VkQueueInfoFFX info;
    info.queue       = queueInfo.queue;
    info.familyIndex = queueInfo.familyIndex;
    info.submitFunc  = queueInfo.submitFunc;
    return info;
}

static ffxReturnCode_t CreateContextAfterVulkanInitialization(
    const ffxProvider_FrameGenerationSwapChain_VK*  provider,
    ffxContext*                                     context,
    ffxCreateContextDescFrameGenerationSwapChainVK* desc,
    Allocator&                                      alloc,
    FfxErrorCode (*getReplacementFunctions)(FfxDevice, FfxSwapchainReplacementFunctions*),
    FfxErrorCode (*replaceSwapchain)(FfxCommandQueue, FfxSwapchain&, const VkSwapchainCreateInfoKHR*, const VkFrameInterpolationInfoFFX*))
{
    void* storage = alloc.alloc(sizeof(InternalFgScContext));
    VERIFY(storage, FFX_API_RETURN_ERROR_MEMORY);
    InternalFgScContext* internal_context = ::new (storage) InternalFgScContext{};
    auto                 rollback         = [&](InternalFgScContext* owned) {
        owned->~InternalFgScContext();
        alloc.dealloc(owned, sizeof(InternalFgScContext));
    };
    std::unique_ptr<InternalFgScContext, decltype(rollback)> owner(internal_context, rollback);
    internal_context->header.provider = provider;

    internal_context->frameInterpolationInfo.physicalDevice    = desc->physicalDevice;
    internal_context->frameInterpolationInfo.device            = desc->device;
    internal_context->frameInterpolationInfo.gameQueue         = convertQueueInfo(desc->gameQueue);
    internal_context->frameInterpolationInfo.asyncComputeQueue = convertQueueInfo(desc->asyncComputeQueue);
    internal_context->frameInterpolationInfo.presentQueue      = convertQueueInfo(desc->presentQueue);
    internal_context->frameInterpolationInfo.imageAcquireQueue = convertQueueInfo(desc->imageAcquireQueue);
    internal_context->frameInterpolationInfo.pAllocator        = desc->allocator;

    TRY2(getReplacementFunctions(internal_context->frameInterpolationInfo.device, &internal_context->replacementFunctions));

    FfxSwapchain       swapChain     = ffxGetSwapchainVK(*desc->swapchain);
    const FfxErrorCode replaceResult = replaceSwapchain(desc->gameQueue.queue, swapChain, &desc->createInfo, &internal_context->frameInterpolationInfo);
    *desc->swapchain                 = ffxGetVKSwapchain(swapChain);
    TRY2(replaceResult);
    internal_context->fiSwapChain = *desc->swapchain = ffxGetVKSwapchain(swapChain);

    *context = owner.release();
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxProvider_FrameGenerationSwapChain_VK::CreateContext(ffxContext* context, ffxCreateContextDescHeader* header, Allocator& alloc) const
{
    VERIFY(context, FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(header, FFX_API_RETURN_ERROR_PARAMETER);

    if (auto desc = ffx::DynamicCast<ffxCreateContextDescFrameGenerationSwapChainVK>(header))
    {
        VERIFY(desc->swapchain, FFX_API_RETURN_ERROR_PARAMETER);
        {
            const ffxCreateBackendVKDesc* backendDesc = nullptr;
            TRY(ValidateBackendChain(header, false, &backendDesc));
            VERIFY(backendDesc, FFX_API_RETURN_ERROR_PARAMETER);

            VkDeviceContext deviceContext       = {};
            deviceContext.vkDevice              = desc->device;
            deviceContext.vkPhysicalDevice      = desc->physicalDevice;
            deviceContext.vkInstance            = backendDesc->vkInstance;
            deviceContext.vkDeviceProcAddr      = backendDesc->vkDeviceProcAddr;
            deviceContext.vkGetInstanceProcAddr = backendDesc->vkGetInstanceProcAddr;

            const bool wrapper_init = InitVulkanWrapper(deviceContext);
            VERIFY(wrapper_init, FFX_API_RETURN_ERROR_RUNTIME_ERROR);
        }

        return CreateContextAfterVulkanInitialization(
            this, context, desc, alloc, ffxGetSwapchainReplacementFunctionsVK, ffxReplaceSwapchainForFrameinterpolationVK);
    }
    else
    {
        ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, "unsupported frame-generation swapchain create descriptor");
        return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }
}

ffxReturnCode_t ffxProvider_FrameGenerationSwapChain_VK::DestroyContext(ffxContext* context, Allocator& alloc) const
{
    VERIFY(context, FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(*context, FFX_API_RETURN_ERROR_PARAMETER);

    InternalFgScContext* internal_context = reinterpret_cast<InternalFgScContext*>(*context);

    if (internal_context->replacementFunctions.destroySwapchainKHR != nullptr)
    {
        internal_context->replacementFunctions.destroySwapchainKHR(
            internal_context->frameInterpolationInfo.device, internal_context->fiSwapChain, internal_context->frameInterpolationInfo.pAllocator);
        internal_context->fiSwapChain = VK_NULL_HANDLE;
    }
    else
    {
        VulkanWrapper().vkDestroySwapchainKHR(
            internal_context->frameInterpolationInfo.device, internal_context->fiSwapChain, internal_context->frameInterpolationInfo.pAllocator);
        internal_context->fiSwapChain = VK_NULL_HANDLE;
    }

    internal_context->~InternalFgScContext();
    alloc.dealloc(internal_context, sizeof(InternalFgScContext));
    *context = nullptr;

    return FFX_API_RETURN_OK;
}

#ifdef FFX_UNIT_TEST
FFX_API_ENTRY ffxReturnCode_t ffxCreateFrameGenerationSwapChainContextForTesting(
    ffxContext*                                     context,
    ffxCreateContextDescFrameGenerationSwapChainVK* desc,
    const ffxAllocationCallbacks*                   allocationCallbacks,
    FfxErrorCode (*getReplacementFunctions)(FfxDevice, FfxSwapchainReplacementFunctions*),
    FfxErrorCode (*replaceSwapchain)(FfxCommandQueue, FfxSwapchain&, const VkSwapchainCreateInfoKHR*, const VkFrameInterpolationInfoFFX*))
{
    VERIFY(context, FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(desc, FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(desc->swapchain, FFX_API_RETURN_ERROR_PARAMETER);
    *context = nullptr;
    Allocator alloc{allocationCallbacks};
    return CreateContextAfterVulkanInitialization(
        &ffxProvider_FrameGenerationSwapChain_VK::Instance, context, desc, alloc, getReplacementFunctions, replaceSwapchain);
}
#endif

ffxReturnCode_t ffxProvider_FrameGenerationSwapChain_VK::Configure(ffxContext* context, const ffxConfigureDescHeader* header) const
{
    VERIFY(header, FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(context, FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(*context, FFX_API_RETURN_ERROR_PARAMETER);

    InternalFgScContext* internal_context = reinterpret_cast<InternalFgScContext*>(*context);
    if (auto desc = ffx::DynamicCast<ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceVK>(header))
    {
        TRY2(ffxRegisterFrameinterpolationUiResourceVK(ffxGetSwapchainVK(internal_context->fiSwapChain), Convert(desc->uiResource), desc->flags));

        return FFX_API_RETURN_OK;
    }
    else
    {
        ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, "unsupported frame-generation swapchain configure descriptor");
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
}

ffxReturnCode_t ffxProvider_FrameGenerationSwapChain_VK::Query(ffxContext* context, ffxQueryDescHeader* header) const
{
    VERIFY(header, FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(context, FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(*context, FFX_API_RETURN_ERROR_PARAMETER);

    InternalFgScContext* internal_context = reinterpret_cast<InternalFgScContext*>(*context);
    if (auto desc = ffx::DynamicCast<ffxQueryDescFrameGenerationSwapChainInterpolationCommandListVK>(header))
    {
        FfxCommandList outCommandList{};
        TRY2(ffxGetFrameinterpolationCommandlistVK(ffxGetSwapchainVK(internal_context->fiSwapChain), outCommandList));
        *desc->pOutCommandList = outCommandList;

        return FFX_API_RETURN_OK;
    }
    else if (auto desc = ffx::DynamicCast<ffxQueryDescFrameGenerationSwapChainInterpolationTextureVK>(header))
    {
        *desc->pOutTexture = Convert(ffxGetFrameinterpolationTextureVK(ffxGetSwapchainVK(internal_context->fiSwapChain)));

        return FFX_API_RETURN_OK;
    }
    else if (auto desc = ffx::DynamicCast<ffxQueryDescSwapchainReplacementFunctionsVK>(header))
    {
        desc->pOutCreateSwapchainFFXAPI     = vkCreateSwapchainFFXAPI;
        desc->pOutDestroySwapchainFFXAPI    = vkDestroySwapchainFFXAPI;
        desc->pOutGetSwapchainImagesKHR     = internal_context->replacementFunctions.getSwapchainImagesKHR;
        desc->pOutAcquireNextImageKHR       = internal_context->replacementFunctions.acquireNextImageKHR;
        desc->pOutQueuePresentKHR           = internal_context->replacementFunctions.queuePresentKHR;
        desc->pOutSetHdrMetadataEXT         = internal_context->replacementFunctions.setHdrMetadataEXT;
        desc->pOutGetLastPresentCountFFXAPI = internal_context->replacementFunctions.getLastPresentCountFFX;  // Same signature so no need for indirection

        return FFX_API_RETURN_OK;
    }
    else
    {
        ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, "unsupported frame-generation swapchain query descriptor");
        return FFX_API_RETURN_ERROR_PARAMETER;
    }
}

ffxReturnCode_t ffxProvider_FrameGenerationSwapChain_VK::Dispatch(ffxContext* context, const ffxDispatchDescHeader* header) const
{
    VERIFY(*context, FFX_API_RETURN_ERROR_PARAMETER);
    InternalFgScContext* internal_context = reinterpret_cast<InternalFgScContext*>(*context);
    if (auto desc = ffx::DynamicCast<ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK>(header))
    {
        const FfxErrorCode waitResult = ffxWaitForPresents(internal_context->fiSwapChain);
        return waitResult == FFX_OK ? FFX_API_RETURN_OK : FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    }
    else
    {
        ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, "unsupported frame-generation swapchain dispatch descriptor");
        return FFX_API_RETURN_ERROR;
    }
}

ffxProvider_FrameGenerationSwapChain_VK ffxProvider_FrameGenerationSwapChain_VK::Instance;
