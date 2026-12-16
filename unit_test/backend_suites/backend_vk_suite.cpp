/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "../framework/test_framework.h"
#include "../framework/vk_test_utils.h"

#include <FidelityFX/host/backends/vk/vk_wrapper.h>
#include <FidelityFX/host/ffx_nss.h>
#include <ffx_api/ffx_api_resource_convert.h>
#include <ffx_api/vk/ffx_api_vk.h>
#include "ffx_nss_private.h"
#include "../../layer/LayerPropertyEnumeration.h"
#include "backends/vk/FrameInterpolationSwapchain/FrameInterpolationSwapchainVK.h"
#include "backends/vk/FrameInterpolationSwapchain/FrameInterpolationSwapchainVK_Helpers.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

VkFormat    ffxGetVkFormatFromSurfaceFormat(FfxSurfaceFormat format);
VkFormat    ffxGetVKUAVFormatFromSurfaceFormat(FfxSurfaceFormat format);
bool        ffxIsSurfaceFormatSRGB(FfxSurfaceFormat format);
const char* ffxGetSurfaceFormatName(FfxSurfaceFormat format) noexcept;

namespace
{
    constexpr uint32_t     barrierTestImageWidth    = 64;
    constexpr uint32_t     barrierTestImageHeight   = 64;
    constexpr uint32_t     barrierTestBytesPerPixel = 4;
    constexpr VkDeviceSize barrierTestImageByteSize = static_cast<VkDeviceSize>(barrierTestImageWidth) * barrierTestImageHeight * barrierTestBytesPerPixel;
    constexpr VkDeviceSize barrierTestBufferSize    = 64;

    struct MemoryTypeSelectionOverride
    {
        bool                                    active                                = false;
        PFN_vkGetInstanceProcAddr               realGetInstanceProcAddr               = nullptr;
        PFN_vkGetDeviceProcAddr                 realGetDeviceProcAddr                 = nullptr;
        PFN_vkGetPhysicalDeviceMemoryProperties realGetPhysicalDeviceMemoryProperties = nullptr;
        PFN_vkGetBufferMemoryRequirements       realGetBufferMemoryRequirements       = nullptr;
        PFN_vkAllocateMemory                    realAllocateMemory                    = nullptr;
        VkPhysicalDeviceMemoryProperties        realMemoryProperties{};
        VkPhysicalDeviceMemoryProperties        memoryProperties{};
        uint32_t                                memoryTypeBits                 = 0;
        uint32_t                                realHostVisibleMemoryTypeIndex = UINT32_MAX;
        uint32_t                                lastAllocatedMemoryTypeIndex   = UINT32_MAX;
    };

    MemoryTypeSelectionOverride gMemorySelectionOverride{};

    struct CopyCommandRecorder
    {
        bool                           active                     = false;
        PFN_vkCmdCopyImage             realCmdCopyImage           = nullptr;
        PFN_vkCmdCopyBufferToImage     realCmdCopyBufferToImage   = nullptr;
        uint32_t                       copyImageCallCount         = 0;
        uint32_t                       copyBufferToImageCallCount = 0;
        std::vector<VkImageCopy>       imageCopies;
        std::vector<VkBufferImageCopy> bufferImageCopies;

        void Reset()
        {
            copyImageCallCount         = 0;
            copyBufferToImageCallCount = 0;
            imageCopies.clear();
            bufferImageCopies.clear();
        }
    };

    CopyCommandRecorder gCopyCommandRecorder{};

    struct ScopedCopyCommandRecorder
    {
        ScopedCopyCommandRecorder()
        {
            gCopyCommandRecorder.Reset();
            gCopyCommandRecorder.active = true;
        }

        ~ScopedCopyCommandRecorder()
        {
            gCopyCommandRecorder.active = false;
            gCopyCommandRecorder.Reset();
        }
    };

    template <typename HandleT>
    HandleT MakeFakeVulkanHandle(uint64_t value)
    {
        if constexpr (std::is_pointer_v<HandleT>)
        {
            // Non-dispatchable Vulkan handles are pointers on 64-bit platforms.
            return reinterpret_cast<HandleT>(static_cast<uintptr_t>(value));
        }
        else
        {
            return static_cast<HandleT>(value);
        }
    }

    constexpr uint64_t     syntheticFakeHandleBase             = 0x1000;
    constexpr VkDeviceSize syntheticTensorMemorySizeBytes      = 256;
    constexpr VkDeviceSize syntheticTensorMemoryAlignmentBytes = 16;
    constexpr uint32_t     syntheticTensorMemoryTypeBits       = 0xFFFFFFFFu;

    struct ResourceLifecycleHook
    {
        bool                                 active                     = false;
        PFN_vkCreateImageView                realCreateImageView        = nullptr;
        PFN_vkDestroyImageView               realDestroyImageView       = nullptr;
        PFN_vkCreateTensorARM                realCreateTensorARM        = nullptr;
        PFN_vkDestroyTensorARM               realDestroyTensorARM       = nullptr;
        PFN_vkGetTensorMemoryRequirementsARM realGetTensorMemoryReqsARM = nullptr;
        PFN_vkBindTensorMemoryARM            realBindTensorMemoryARM    = nullptr;
        PFN_vkCreateTensorViewARM            realCreateTensorViewARM    = nullptr;
        PFN_vkDestroyTensorViewARM           realDestroyTensorViewARM   = nullptr;
        VkResult                             bindTensorMemoryResult     = VK_SUCCESS;
        VkResult                             createTensorViewResult     = VK_SUCCESS;
        uint32_t                             failCreateImageViewAt      = 0;
        uint32_t                             bindTensorMemoryCalls      = 0;
        uint32_t                             createImageViewCalls       = 0;
        uint32_t                             destroyImageViewCalls      = 0;
        uint32_t                             destroyTensorCalls         = 0;
        uint32_t                             destroyTensorViewCalls     = 0;
        uint64_t                             nextFakeHandleValue        = syntheticFakeHandleBase;
        VkTensorARM                          lastCreatedTensor          = VK_NULL_HANDLE;
        VkTensorARM                          lastDestroyedTensor        = VK_NULL_HANDLE;
        VkTensorViewARM                      lastCreatedTensorView      = VK_NULL_HANDLE;
        VkTensorViewARM                      lastDestroyedTensorView    = VK_NULL_HANDLE;

        void Reset()
        {
            bindTensorMemoryResult  = VK_SUCCESS;
            createTensorViewResult  = VK_SUCCESS;
            failCreateImageViewAt   = 0;
            bindTensorMemoryCalls   = 0;
            createImageViewCalls    = 0;
            destroyImageViewCalls   = 0;
            destroyTensorCalls      = 0;
            destroyTensorViewCalls  = 0;
            nextFakeHandleValue     = syntheticFakeHandleBase;
            lastCreatedTensor       = VK_NULL_HANDLE;
            lastDestroyedTensor     = VK_NULL_HANDLE;
            lastCreatedTensorView   = VK_NULL_HANDLE;
            lastDestroyedTensorView = VK_NULL_HANDLE;
        }
    };

    ResourceLifecycleHook gResourceLifecycleHook{};

    struct ScopedResourceLifecycleHook
    {
        ScopedResourceLifecycleHook()
        {
            gResourceLifecycleHook.Reset();
            gResourceLifecycleHook.active = true;
        }

        ~ScopedResourceLifecycleHook()
        {
            gResourceLifecycleHook.active = false;
            gResourceLifecycleHook.Reset();
        }
    };

    VKAPI_ATTR VkResult VKAPI_CALL InterceptCreateTensorARM(VkDevice                     device,
                                                            const VkTensorCreateInfoARM* pCreateInfo,
                                                            const VkAllocationCallbacks* pAllocator,
                                                            VkTensorARM*                 pTensor)
    {
        if (!gResourceLifecycleHook.active)
        {
            return gResourceLifecycleHook.realCreateTensorARM != nullptr ? gResourceLifecycleHook.realCreateTensorARM(device, pCreateInfo, pAllocator, pTensor)
                                                                         : VK_ERROR_EXTENSION_NOT_PRESENT;
        }
        if (pTensor == nullptr)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        *pTensor                                 = MakeFakeVulkanHandle<VkTensorARM>(gResourceLifecycleHook.nextFakeHandleValue++);
        gResourceLifecycleHook.lastCreatedTensor = *pTensor;
        return VK_SUCCESS;
    }

    VKAPI_ATTR void VKAPI_CALL InterceptDestroyTensorARM(VkDevice device, VkTensorARM tensor, const VkAllocationCallbacks* pAllocator)
    {
        if (!gResourceLifecycleHook.active)
        {
            if (gResourceLifecycleHook.realDestroyTensorARM != nullptr)
            {
                gResourceLifecycleHook.realDestroyTensorARM(device, tensor, pAllocator);
            }
            return;
        }
        ++gResourceLifecycleHook.destroyTensorCalls;
        gResourceLifecycleHook.lastDestroyedTensor = tensor;
    }

    VKAPI_ATTR void VKAPI_CALL InterceptGetTensorMemoryRequirementsARM(VkDevice                                 device,
                                                                       const VkTensorMemoryRequirementsInfoARM* pInfo,
                                                                       VkMemoryRequirements2*                   pMemoryRequirements)
    {
        if (!gResourceLifecycleHook.active)
        {
            if (gResourceLifecycleHook.realGetTensorMemoryReqsARM != nullptr)
            {
                gResourceLifecycleHook.realGetTensorMemoryReqsARM(device, pInfo, pMemoryRequirements);
            }
            return;
        }
        if (pMemoryRequirements != nullptr)
        {
            pMemoryRequirements->memoryRequirements.size           = syntheticTensorMemorySizeBytes;
            pMemoryRequirements->memoryRequirements.alignment      = syntheticTensorMemoryAlignmentBytes;
            pMemoryRequirements->memoryRequirements.memoryTypeBits = syntheticTensorMemoryTypeBits;
        }
    }

    VKAPI_ATTR VkResult VKAPI_CALL InterceptBindTensorMemoryARM(VkDevice device, uint32_t bindInfoCount, const VkBindTensorMemoryInfoARM* pBindInfos)
    {
        if (!gResourceLifecycleHook.active)
        {
            return gResourceLifecycleHook.realBindTensorMemoryARM != nullptr ? gResourceLifecycleHook.realBindTensorMemoryARM(device, bindInfoCount, pBindInfos)
                                                                             : VK_ERROR_EXTENSION_NOT_PRESENT;
        }
        ++gResourceLifecycleHook.bindTensorMemoryCalls;
        return gResourceLifecycleHook.bindTensorMemoryResult;
    }

    VKAPI_ATTR VkResult VKAPI_CALL InterceptCreateTensorViewARM(VkDevice                         device,
                                                                const VkTensorViewCreateInfoARM* pCreateInfo,
                                                                const VkAllocationCallbacks*     pAllocator,
                                                                VkTensorViewARM*                 pView)
    {
        if (!gResourceLifecycleHook.active)
        {
            return gResourceLifecycleHook.realCreateTensorViewARM != nullptr
                       ? gResourceLifecycleHook.realCreateTensorViewARM(device, pCreateInfo, pAllocator, pView)
                       : VK_ERROR_EXTENSION_NOT_PRESENT;
        }
        if (gResourceLifecycleHook.createTensorViewResult != VK_SUCCESS)
        {
            return gResourceLifecycleHook.createTensorViewResult;
        }
        if (pView == nullptr)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        *pView                                       = MakeFakeVulkanHandle<VkTensorViewARM>(gResourceLifecycleHook.nextFakeHandleValue++);
        gResourceLifecycleHook.lastCreatedTensorView = *pView;
        return VK_SUCCESS;
    }

    VKAPI_ATTR void VKAPI_CALL InterceptDestroyTensorViewARM(VkDevice device, VkTensorViewARM tensorView, const VkAllocationCallbacks* pAllocator)
    {
        if (!gResourceLifecycleHook.active)
        {
            if (gResourceLifecycleHook.realDestroyTensorViewARM != nullptr)
            {
                gResourceLifecycleHook.realDestroyTensorViewARM(device, tensorView, pAllocator);
            }
            return;
        }
        ++gResourceLifecycleHook.destroyTensorViewCalls;
        gResourceLifecycleHook.lastDestroyedTensorView = tensorView;
    }

    struct BarrierAndViewRecorder
    {
        bool                               active                  = false;
        PFN_vkCmdPipelineBarrier2          realCmdPipelineBarrier2 = nullptr;
        PFN_vkCreateImage                  realCreateImage         = nullptr;
        std::vector<VkImageMemoryBarrier2> imageBarriers;
        std::vector<VkImageCreateInfo>     createdImages;
        std::vector<VkImageViewCreateInfo> imageViews;
        std::vector<VkDescriptorImageInfo> updatedSampledImages;

        void Reset()
        {
            imageBarriers.clear();
            createdImages.clear();
            imageViews.clear();
            updatedSampledImages.clear();
        }
    };

    BarrierAndViewRecorder gBarrierAndViewRecorder{};

    struct ScopedBarrierAndViewRecorder
    {
        ScopedBarrierAndViewRecorder()
        {
            gBarrierAndViewRecorder.Reset();
            gBarrierAndViewRecorder.active = true;
        }

        ~ScopedBarrierAndViewRecorder()
        {
            gBarrierAndViewRecorder.active = false;
            gBarrierAndViewRecorder.Reset();
        }
    };

    VKAPI_ATTR void VKAPI_CALL InterceptCmdPipelineBarrier2(VkCommandBuffer commandBuffer, const VkDependencyInfo* pDependencyInfo)
    {
        if (gBarrierAndViewRecorder.active && pDependencyInfo != nullptr && pDependencyInfo->pImageMemoryBarriers != nullptr)
        {
            gBarrierAndViewRecorder.imageBarriers.insert(gBarrierAndViewRecorder.imageBarriers.end(),
                                                         pDependencyInfo->pImageMemoryBarriers,
                                                         pDependencyInfo->pImageMemoryBarriers + pDependencyInfo->imageMemoryBarrierCount);
        }
        gBarrierAndViewRecorder.realCmdPipelineBarrier2(commandBuffer, pDependencyInfo);
    }

    VKAPI_ATTR VkResult VKAPI_CALL InterceptCreateImage(VkDevice                     device,
                                                        const VkImageCreateInfo*     pCreateInfo,
                                                        const VkAllocationCallbacks* pAllocator,
                                                        VkImage*                     pImage)
    {
        if (gBarrierAndViewRecorder.active && pCreateInfo != nullptr)
        {
            gBarrierAndViewRecorder.createdImages.push_back(*pCreateInfo);
        }
        return gBarrierAndViewRecorder.realCreateImage(device, pCreateInfo, pAllocator, pImage);
    }

    VKAPI_ATTR VkResult VKAPI_CALL InterceptCreateImageView(VkDevice                     device,
                                                            const VkImageViewCreateInfo* pCreateInfo,
                                                            const VkAllocationCallbacks* pAllocator,
                                                            VkImageView*                 pView)
    {
        if (gResourceLifecycleHook.active)
        {
            ++gResourceLifecycleHook.createImageViewCalls;
            if (gResourceLifecycleHook.failCreateImageViewAt > 0 && gResourceLifecycleHook.createImageViewCalls == gResourceLifecycleHook.failCreateImageViewAt)
            {
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
        }
        if (gBarrierAndViewRecorder.active && pCreateInfo != nullptr)
        {
            gBarrierAndViewRecorder.imageViews.push_back(*pCreateInfo);
        }
        return gResourceLifecycleHook.realCreateImageView(device, pCreateInfo, pAllocator, pView);
    }

    VKAPI_ATTR void VKAPI_CALL InterceptDestroyImageView(VkDevice device, VkImageView imageView, const VkAllocationCallbacks* pAllocator)
    {
        if (gResourceLifecycleHook.active)
        {
            ++gResourceLifecycleHook.destroyImageViewCalls;
        }
        gResourceLifecycleHook.realDestroyImageView(device, imageView, pAllocator);
    }

    struct UboTestHook
    {
        bool                                active                          = false;
        bool                                overrideDeviceProperties        = false;
        VkDeviceSize                        minUniformBufferOffsetAlignment = 0;
        VkDeviceSize                        nonCoherentAtomSize             = 0;
        VkDeviceSize                        overrideMemoryAlignment         = 0;
        PFN_vkGetPhysicalDeviceProperties   realGetPhysicalDeviceProperties = nullptr;
        PFN_vkMapMemory                     realMapMemory                   = nullptr;
        PFN_vkFlushMappedMemoryRanges       realFlushMappedMemoryRanges     = nullptr;
        PFN_vkUpdateDescriptorSets          realUpdateDescriptorSets        = nullptr;
        uint32_t                            mapCallCount                    = 0;
        VkDeviceSize                        lastMapOffset                   = 0;
        VkDeviceSize                        lastMapSize                     = 0;
        std::vector<VkMappedMemoryRange>    flushedRanges;
        std::vector<VkDescriptorBufferInfo> updatedUniformBuffers;

        void Reset()
        {
            overrideDeviceProperties        = false;
            minUniformBufferOffsetAlignment = 0;
            nonCoherentAtomSize             = 0;
            overrideMemoryAlignment         = 0;
            mapCallCount                    = 0;
            lastMapOffset                   = 0;
            lastMapSize                     = 0;
            flushedRanges.clear();
            updatedUniformBuffers.clear();
        }
    };

    UboTestHook gUboTestHook{};

    struct ScopedUboTestHook
    {
        ScopedUboTestHook()
        {
            gUboTestHook.Reset();
            gUboTestHook.active = true;
        }

        ~ScopedUboTestHook()
        {
            gUboTestHook.active = false;
            gUboTestHook.Reset();
        }
    };

    VKAPI_ATTR void VKAPI_CALL InterceptGetPhysicalDeviceProperties(VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties* pProperties)
    {
        gUboTestHook.realGetPhysicalDeviceProperties(physicalDevice, pProperties);
        if (gUboTestHook.active && gUboTestHook.overrideDeviceProperties && pProperties != nullptr)
        {
            if (gUboTestHook.minUniformBufferOffsetAlignment > 0)
            {
                pProperties->limits.minUniformBufferOffsetAlignment = gUboTestHook.minUniformBufferOffsetAlignment;
            }
            if (gUboTestHook.nonCoherentAtomSize > 0)
            {
                pProperties->limits.nonCoherentAtomSize = gUboTestHook.nonCoherentAtomSize;
            }
        }
    }

    VKAPI_ATTR VkResult VKAPI_CALL
    InterceptMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void** ppData)
    {
        if (gUboTestHook.active)
        {
            ++gUboTestHook.mapCallCount;
            gUboTestHook.lastMapOffset = offset;
            gUboTestHook.lastMapSize   = size;
        }
        return gUboTestHook.realMapMemory(device, memory, offset, size, flags, ppData);
    }

    VKAPI_ATTR VkResult VKAPI_CALL InterceptFlushMappedMemoryRanges(VkDevice device, uint32_t memoryRangeCount, const VkMappedMemoryRange* pMemoryRanges)
    {
        if (gUboTestHook.active && pMemoryRanges != nullptr)
        {
            gUboTestHook.flushedRanges.insert(gUboTestHook.flushedRanges.end(), pMemoryRanges, pMemoryRanges + memoryRangeCount);
        }
        return gUboTestHook.realFlushMappedMemoryRanges(device, memoryRangeCount, pMemoryRanges);
    }

    VKAPI_ATTR void VKAPI_CALL InterceptUpdateDescriptorSets(VkDevice                    device,
                                                             uint32_t                    descriptorWriteCount,
                                                             const VkWriteDescriptorSet* pDescriptorWrites,
                                                             uint32_t                    descriptorCopyCount,
                                                             const VkCopyDescriptorSet*  pDescriptorCopies)
    {
        if (gUboTestHook.active && pDescriptorWrites != nullptr)
        {
            for (uint32_t i = 0; i < descriptorWriteCount; ++i)
            {
                const VkWriteDescriptorSet& write = pDescriptorWrites[i];
                if (write.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && write.pBufferInfo != nullptr)
                {
                    gUboTestHook.updatedUniformBuffers.insert(
                        gUboTestHook.updatedUniformBuffers.end(), write.pBufferInfo, write.pBufferInfo + write.descriptorCount);
                }
            }
        }
        if (gBarrierAndViewRecorder.active && pDescriptorWrites != nullptr)
        {
            for (uint32_t i = 0; i < descriptorWriteCount; ++i)
            {
                const VkWriteDescriptorSet& write = pDescriptorWrites[i];
                if (write.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE && write.pImageInfo != nullptr)
                {
                    gBarrierAndViewRecorder.updatedSampledImages.insert(
                        gBarrierAndViewRecorder.updatedSampledImages.end(), write.pImageInfo, write.pImageInfo + write.descriptorCount);
                }
            }
        }
        gUboTestHook.realUpdateDescriptorSets(device, descriptorWriteCount, pDescriptorWrites, descriptorCopyCount, pDescriptorCopies);
    }

    VKAPI_ATTR void VKAPI_CALL InterceptCmdCopyImage(VkCommandBuffer    commandBuffer,
                                                     VkImage            srcImage,
                                                     VkImageLayout      srcImageLayout,
                                                     VkImage            dstImage,
                                                     VkImageLayout      dstImageLayout,
                                                     uint32_t           regionCount,
                                                     const VkImageCopy* pRegions)
    {
        if (gCopyCommandRecorder.active)
        {
            ++gCopyCommandRecorder.copyImageCallCount;
            if (pRegions != nullptr)
            {
                gCopyCommandRecorder.imageCopies.insert(gCopyCommandRecorder.imageCopies.end(), pRegions, pRegions + regionCount);
            }
        }
        gCopyCommandRecorder.realCmdCopyImage(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions);
    }

    VKAPI_ATTR void VKAPI_CALL InterceptCmdCopyBufferToImage(VkCommandBuffer          commandBuffer,
                                                             VkBuffer                 srcBuffer,
                                                             VkImage                  dstImage,
                                                             VkImageLayout            dstImageLayout,
                                                             uint32_t                 regionCount,
                                                             const VkBufferImageCopy* pRegions)
    {
        if (gCopyCommandRecorder.active)
        {
            ++gCopyCommandRecorder.copyBufferToImageCallCount;
            if (pRegions != nullptr)
            {
                gCopyCommandRecorder.bufferImageCopies.insert(gCopyCommandRecorder.bufferImageCopies.end(), pRegions, pRegions + regionCount);
            }
        }
        gCopyCommandRecorder.realCmdCopyBufferToImage(commandBuffer, srcBuffer, dstImage, dstImageLayout, regionCount, pRegions);
    }

    VKAPI_ATTR void VKAPI_CALL InterceptGetPhysicalDeviceMemoryProperties(VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties* pMemoryProperties)
    {
        if (gMemorySelectionOverride.active && pMemoryProperties != nullptr)
        {
            *pMemoryProperties = gMemorySelectionOverride.memoryProperties;
            return;
        }
        gMemorySelectionOverride.realGetPhysicalDeviceMemoryProperties(physicalDevice, pMemoryProperties);
    }

    VKAPI_ATTR void VKAPI_CALL InterceptGetBufferMemoryRequirements(VkDevice device, VkBuffer buffer, VkMemoryRequirements* pMemoryRequirements)
    {
        gMemorySelectionOverride.realGetBufferMemoryRequirements(device, buffer, pMemoryRequirements);
        if (gUboTestHook.active && gUboTestHook.overrideMemoryAlignment > 0 && pMemoryRequirements != nullptr)
        {
            pMemoryRequirements->alignment = gUboTestHook.overrideMemoryAlignment;
        }
        if (gMemorySelectionOverride.active && pMemoryRequirements != nullptr)
        {
            const uint32_t realMemoryTypeBits                       = pMemoryRequirements->memoryTypeBits;
            gMemorySelectionOverride.realHostVisibleMemoryTypeIndex = UINT32_MAX;
            for (uint32_t index = 0; index < gMemorySelectionOverride.realMemoryProperties.memoryTypeCount; ++index)
            {
                const VkMemoryPropertyFlags flags = gMemorySelectionOverride.realMemoryProperties.memoryTypes[index].propertyFlags;
                if ((realMemoryTypeBits & (1u << index)) != 0 && (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0)
                {
                    gMemorySelectionOverride.realHostVisibleMemoryTypeIndex = index;
                    break;
                }
            }
            pMemoryRequirements->memoryTypeBits = gMemorySelectionOverride.memoryTypeBits;
        }
    }

    VKAPI_ATTR VkResult VKAPI_CALL InterceptAllocateMemory(VkDevice                     device,
                                                           const VkMemoryAllocateInfo*  pAllocateInfo,
                                                           const VkAllocationCallbacks* pAllocator,
                                                           VkDeviceMemory*              pMemory)
    {
        if (!gMemorySelectionOverride.active || pAllocateInfo == nullptr)
        {
            return gMemorySelectionOverride.realAllocateMemory(device, pAllocateInfo, pAllocator, pMemory);
        }

        gMemorySelectionOverride.lastAllocatedMemoryTypeIndex = pAllocateInfo->memoryTypeIndex;
        if (gMemorySelectionOverride.realHostVisibleMemoryTypeIndex == UINT32_MAX)
        {
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }

        VkMemoryAllocateInfo realAllocateInfo = *pAllocateInfo;
        realAllocateInfo.memoryTypeIndex      = gMemorySelectionOverride.realHostVisibleMemoryTypeIndex;
        return gMemorySelectionOverride.realAllocateMemory(device, &realAllocateInfo, pAllocator, pMemory);
    }

    VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL InterceptGetInstanceProcAddr(VkInstance instance, const char* pName)
    {
        if (pName != nullptr)
        {
            if (std::strcmp(pName, "vkGetPhysicalDeviceMemoryProperties") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptGetPhysicalDeviceMemoryProperties);
            }
            if (std::strcmp(pName, "vkGetPhysicalDeviceProperties") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptGetPhysicalDeviceProperties);
            }
        }
        return gMemorySelectionOverride.realGetInstanceProcAddr(instance, pName);
    }

    VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL InterceptGetDeviceProcAddr(VkDevice device, const char* pName)
    {
        if (pName != nullptr)
        {
            if (std::strcmp(pName, "vkGetBufferMemoryRequirements") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptGetBufferMemoryRequirements);
            }
            if (std::strcmp(pName, "vkAllocateMemory") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptAllocateMemory);
            }
            if (std::strcmp(pName, "vkMapMemory") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptMapMemory);
            }
            if (std::strcmp(pName, "vkFlushMappedMemoryRanges") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptFlushMappedMemoryRanges);
            }
            if (std::strcmp(pName, "vkUpdateDescriptorSets") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptUpdateDescriptorSets);
            }
            if (std::strcmp(pName, "vkCmdCopyImage") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptCmdCopyImage);
            }
            if (std::strcmp(pName, "vkCmdCopyBufferToImage") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptCmdCopyBufferToImage);
            }
            if (std::strcmp(pName, "vkCmdPipelineBarrier2") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptCmdPipelineBarrier2);
            }
            if (std::strcmp(pName, "vkCreateImage") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptCreateImage);
            }
            if (std::strcmp(pName, "vkCreateImageView") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptCreateImageView);
            }
            if (std::strcmp(pName, "vkDestroyImageView") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptDestroyImageView);
            }
            if (std::strcmp(pName, "vkCreateTensorARM") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptCreateTensorARM);
            }
            if (std::strcmp(pName, "vkDestroyTensorARM") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptDestroyTensorARM);
            }
            if (std::strcmp(pName, "vkGetTensorMemoryRequirementsARM") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptGetTensorMemoryRequirementsARM);
            }
            if (std::strcmp(pName, "vkBindTensorMemoryARM") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptBindTensorMemoryARM);
            }
            if (std::strcmp(pName, "vkCreateTensorViewARM") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptCreateTensorViewARM);
            }
            if (std::strcmp(pName, "vkDestroyTensorViewARM") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptDestroyTensorViewARM);
            }
        }
        return gMemorySelectionOverride.realGetDeviceProcAddr(device, pName);
    }

    VkDeviceContext MakeDeviceContext(const unit_test::vk::VulkanContext& vkContext)
    {
        gMemorySelectionOverride.realGetInstanceProcAddr = vkContext.getInstanceProcAddr;
        gMemorySelectionOverride.realGetDeviceProcAddr   = vkContext.getDeviceProcAddr;
        gMemorySelectionOverride.realGetPhysicalDeviceMemoryProperties =
            reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(vkContext.getInstanceProcAddr(vkContext.instance, "vkGetPhysicalDeviceMemoryProperties"));
        gMemorySelectionOverride.realGetBufferMemoryRequirements =
            reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(vkContext.getDeviceProcAddr(vkContext.device, "vkGetBufferMemoryRequirements"));
        gMemorySelectionOverride.realAllocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(vkContext.getDeviceProcAddr(vkContext.device, "vkAllocateMemory"));
        gUboTestHook.realGetPhysicalDeviceProperties =
            reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(vkContext.getInstanceProcAddr(vkContext.instance, "vkGetPhysicalDeviceProperties"));
        gUboTestHook.realMapMemory = reinterpret_cast<PFN_vkMapMemory>(vkContext.getDeviceProcAddr(vkContext.device, "vkMapMemory"));
        gUboTestHook.realFlushMappedMemoryRanges =
            reinterpret_cast<PFN_vkFlushMappedMemoryRanges>(vkContext.getDeviceProcAddr(vkContext.device, "vkFlushMappedMemoryRanges"));
        gUboTestHook.realUpdateDescriptorSets =
            reinterpret_cast<PFN_vkUpdateDescriptorSets>(vkContext.getDeviceProcAddr(vkContext.device, "vkUpdateDescriptorSets"));
        gCopyCommandRecorder.realCmdCopyImage = reinterpret_cast<PFN_vkCmdCopyImage>(vkContext.getDeviceProcAddr(vkContext.device, "vkCmdCopyImage"));
        gCopyCommandRecorder.realCmdCopyBufferToImage =
            reinterpret_cast<PFN_vkCmdCopyBufferToImage>(vkContext.getDeviceProcAddr(vkContext.device, "vkCmdCopyBufferToImage"));
        gResourceLifecycleHook.realCreateImageView =
            reinterpret_cast<PFN_vkCreateImageView>(vkContext.getDeviceProcAddr(vkContext.device, "vkCreateImageView"));
        gResourceLifecycleHook.realDestroyImageView =
            reinterpret_cast<PFN_vkDestroyImageView>(vkContext.getDeviceProcAddr(vkContext.device, "vkDestroyImageView"));
        gResourceLifecycleHook.realCreateTensorARM =
            reinterpret_cast<PFN_vkCreateTensorARM>(vkContext.getDeviceProcAddr(vkContext.device, "vkCreateTensorARM"));
        gResourceLifecycleHook.realDestroyTensorARM =
            reinterpret_cast<PFN_vkDestroyTensorARM>(vkContext.getDeviceProcAddr(vkContext.device, "vkDestroyTensorARM"));
        gResourceLifecycleHook.realGetTensorMemoryReqsARM =
            reinterpret_cast<PFN_vkGetTensorMemoryRequirementsARM>(vkContext.getDeviceProcAddr(vkContext.device, "vkGetTensorMemoryRequirementsARM"));
        gResourceLifecycleHook.realBindTensorMemoryARM =
            reinterpret_cast<PFN_vkBindTensorMemoryARM>(vkContext.getDeviceProcAddr(vkContext.device, "vkBindTensorMemoryARM"));
        gResourceLifecycleHook.realCreateTensorViewARM =
            reinterpret_cast<PFN_vkCreateTensorViewARM>(vkContext.getDeviceProcAddr(vkContext.device, "vkCreateTensorViewARM"));
        gResourceLifecycleHook.realDestroyTensorViewARM =
            reinterpret_cast<PFN_vkDestroyTensorViewARM>(vkContext.getDeviceProcAddr(vkContext.device, "vkDestroyTensorViewARM"));
        gBarrierAndViewRecorder.realCmdPipelineBarrier2 =
            reinterpret_cast<PFN_vkCmdPipelineBarrier2>(vkContext.getDeviceProcAddr(vkContext.device, "vkCmdPipelineBarrier2"));
        gBarrierAndViewRecorder.realCreateImage = reinterpret_cast<PFN_vkCreateImage>(vkContext.getDeviceProcAddr(vkContext.device, "vkCreateImage"));

        VkDeviceContext deviceContext{};
        deviceContext.vkDevice              = vkContext.device;
        deviceContext.vkPhysicalDevice      = vkContext.physicalDevice;
        deviceContext.vkInstance            = vkContext.instance;
        deviceContext.vkDeviceProcAddr      = &InterceptGetDeviceProcAddr;
        deviceContext.vkGetInstanceProcAddr = &InterceptGetInstanceProcAddr;
        return deviceContext;
    }

    bool CreateBackendInterfaceWithMaxContexts(unit_test::vk::VulkanContext& vkContext,
                                               FfxInterface&                 outInterface,
                                               std::vector<uint8_t>&         scratch,
                                               size_t                        maxContexts)
    {
        VkDeviceContext deviceContext = MakeDeviceContext(vkContext);

        const size_t scratchSize = ffxGetScratchMemorySizeVK(deviceContext, maxContexts);
        UNIT_TEST_CHECK(scratchSize > 0);
        scratch.resize(scratchSize);

        const FfxDevice device = ffxGetDeviceVK(&deviceContext);
        UNIT_TEST_CHECK(device != nullptr);
        UNIT_TEST_CHECK(ffxGetInterfaceVK(&outInterface, device, scratch.data(), scratch.size(), maxContexts) == FFX_OK);
        return true;
    }

    bool CreateBackendInterface(unit_test::vk::VulkanContext& vkContext, FfxInterface& outInterface, std::vector<uint8_t>& scratch)
    {
        return CreateBackendInterfaceWithMaxContexts(vkContext, outInterface, scratch, 8);
    }

    bool CreateTestComputePipeline(FfxInterface& backendInterface, uint32_t effectContextId, FfxPipelineState& outPipeline)
    {
        FfxRootConstantDescription rootConst{};
        rootConst.size  = sizeof(uint32_t);
        rootConst.stage = FFX_BIND_COMPUTE_SHADER_STAGE;

        std::array<FfxSamplerDescription, 2> samplers{{
            {FFX_FILTER_TYPE_MINMAGMIP_POINT, FFX_ADDRESS_MODE_CLAMP, FFX_ADDRESS_MODE_CLAMP, FFX_ADDRESS_MODE_CLAMP, FFX_BIND_COMPUTE_SHADER_STAGE, false},
            {FFX_FILTER_TYPE_MINMAGMIP_LINEAR, FFX_ADDRESS_MODE_CLAMP, FFX_ADDRESS_MODE_CLAMP, FFX_ADDRESS_MODE_CLAMP, FFX_BIND_COMPUTE_SHADER_STAGE, false},
        }};

        FfxPipelineDescription desc{};
        desc.stage                   = FFX_BIND_COMPUTE_SHADER_STAGE;
        desc.rootConstantBufferCount = 1;
        desc.rootConstants           = &rootConst;
        desc.samplerCount            = static_cast<uint32_t>(samplers.size());
        desc.samplers                = samplers.data();
        std::strncpy(desc.name, "unit_test_compute_cb", FFX_RESOURCE_NAME_SIZE - 1);

        return backendInterface.fpCreateComputePipeline(&backendInterface,
                                                        FFX_EFFECT_NSS,
                                                        FFX_NSS_PASS_GENERATE_OFFSET_LUT,
                                                        NSS_SHADER_PERMUTATION_DISABLE_16BIT,
                                                        &desc,
                                                        effectContextId,
                                                        &outPipeline) == FFX_OK;
    }

    bool CreateDummyImageResource(FfxInterface& backendInterface, uint32_t effectContextId, FfxResourceInternal& outResource)
    {
        FfxCreateResourceDescription desc{};
        desc.heapType                     = FFX_HEAP_TYPE_DEFAULT;
        desc.resourceDescription.type     = FFX_RESOURCE_TYPE_TEXTURE2D;
        desc.resourceDescription.format   = FFX_SURFACE_FORMAT_R32G32B32A32_UINT;
        desc.resourceDescription.width    = 8;
        desc.resourceDescription.height   = 8;
        desc.resourceDescription.depth    = 1;
        desc.resourceDescription.mipCount = 1;
        desc.resourceDescription.usage    = static_cast<FfxResourceUsage>(FFX_RESOURCE_USAGE_UAV | FFX_RESOURCE_USAGE_RENDERTARGET);
        desc.initialState                 = FFX_RESOURCE_STATE_GENERIC_UAV;
        desc.name                         = "unit_test_cb_dummy_image";
        desc.initData.type                = FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED;
        return backendInterface.fpCreateResource(&backendInterface, &desc, effectContextId, &outResource) == FFX_OK;
    }

    FfxGpuJobDescription MakeComputeConstantJob(const FfxPipelineState& pipeline, FfxResourceInternal dummyResource, uint32_t* data, uint32_t num32BitEntries)
    {
        FfxGpuJobDescription job{};
        job.jobType                            = FFX_GPU_JOB_COMPUTE;
        job.computeJobDescriptor.pipeline      = pipeline;
        job.computeJobDescriptor.dimensions[0] = 1;
        job.computeJobDescriptor.dimensions[1] = 1;
        job.computeJobDescriptor.dimensions[2] = 1;
        for (uint32_t i = 0; i < pipeline.srvTextureCount; ++i)
        {
            job.computeJobDescriptor.srvTextures[i].resource = dummyResource;
        }
        for (uint32_t i = 0; i < pipeline.uavTextureCount; ++i)
        {
            job.computeJobDescriptor.uavTextures[i].resource = dummyResource;
            job.computeJobDescriptor.uavTextures[i].mip      = 0;
        }
        job.computeJobDescriptor.cbs[0].data            = data;
        job.computeJobDescriptor.cbs[0].num32BitEntries = num32BitEntries;
        return job;
    }

    FfxErrorCode ExecuteRecordedComputeBatch(unit_test::vk::VulkanContext&             vkContext,
                                             FfxInterface&                             backendInterface,
                                             uint32_t                                  effectContextId,
                                             const FfxPipelineState&                   pipeline,
                                             FfxResourceInternal                       dummyResource,
                                             const std::vector<std::vector<uint32_t>>& payloads)
    {
        for (const auto& payload : payloads)
        {
            const FfxGpuJobDescription job =
                MakeComputeConstantJob(pipeline, dummyResource, const_cast<uint32_t*>(payload.data()), static_cast<uint32_t>(payload.size()));
            const FfxErrorCode scheduleResult = backendInterface.fpScheduleGpuJob(&backendInterface, &job);
            if (scheduleResult != FFX_OK)
            {
                return scheduleResult;
            }
        }

        VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
        std::string     errorMessage;
        if (!unit_test::vk::BeginCommandBuffer(vkContext, commandBuffer, &errorMessage))
        {
            return FFX_ERROR_BACKEND_API_ERROR;
        }

        const FfxErrorCode execResult = backendInterface.fpExecuteGpuJobs(&backendInterface, ffxGetCommandListVK(commandBuffer), effectContextId);
        vkEndCommandBuffer(commandBuffer);
        vkFreeCommandBuffers(vkContext.device, vkContext.commandPool, 1, &commandBuffer);
        return execResult;
    }

    struct CommandPoolFixture
    {
        static CommandPoolFixture*   active;
        unit_test::vk::VulkanContext context{};
        VkFunctionTable              saved{};
        VkFunctionTable*             functions = nullptr;
        std::string                  error;
        uint32_t                     freedBuffers        = 0;
        uint32_t                     destroyedPools      = 0;
        uint32_t                     destroyedSemaphores = 0;
        uint32_t                     queries             = 0;
        uint32_t                     waits               = 0;
        uint64_t                     counterValue        = 0;
        uint64_t                     targetValue         = 0;
        uint64_t                     waitTimeout         = UINT64_MAX;
        VkResult                     endResult           = VK_SUCCESS;
        VkResult                     submitResult        = VK_SUCCESS;
        VkResult                     queryResult         = VK_SUCCESS;
        VkResult                     waitResult          = VK_SUCCESS;
        bool                         completeOnSubmit    = true;

        ~CommandPoolFixture()
        {
            if (functions)
                *functions = saved;
            active = nullptr;
            unit_test::vk::DestroyVulkanContext(context);
        }

        bool Initialize()
        {
            if (!unit_test::vk::InitializeVulkanContext(context, &error) || !InitVulkanWrapper(MakeDeviceContext(context)))
                return false;
            active    = this;
            functions = &const_cast<VkFunctionTable&>(FiVulkanWrapper());
            saved     = *functions;
            // Fake handles are consumed only by the mocked command-list dispatch below.
            functions->vkCreateCommandPool = [](VkDevice, const VkCommandPoolCreateInfo*, const VkAllocationCallbacks*, VkCommandPool* pool) -> VkResult {
                *pool = reinterpret_cast<VkCommandPool>(uintptr_t{1});
                return VK_SUCCESS;
            };
            functions->vkAllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer* buffer) -> VkResult {
                *buffer = reinterpret_cast<VkCommandBuffer>(uintptr_t{2});
                return VK_SUCCESS;
            };
            functions->vkCreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore* semaphore) -> VkResult {
                *semaphore = reinterpret_cast<VkSemaphore>(uintptr_t{3});
                return VK_SUCCESS;
            };
            functions->vkResetCommandPool   = [](VkDevice, VkCommandPool, VkCommandPoolResetFlags) -> VkResult { return VK_SUCCESS; };
            functions->vkResetCommandBuffer = [](VkCommandBuffer, VkCommandBufferResetFlags) -> VkResult { return VK_SUCCESS; };
            functions->vkBeginCommandBuffer = [](VkCommandBuffer, const VkCommandBufferBeginInfo*) -> VkResult { return VK_SUCCESS; };
            functions->vkEndCommandBuffer   = [](VkCommandBuffer) -> VkResult { return active->endResult; };
            functions->vkQueueSubmit        = [](VkQueue, uint32_t, const VkSubmitInfo* submit, VkFence) -> VkResult {
                const auto* timeline = static_cast<const VkTimelineSemaphoreSubmitInfo*>(submit->pNext);
                active->targetValue  = timeline->pSignalSemaphoreValues[timeline->signalSemaphoreValueCount - 1];
                if (active->submitResult == VK_SUCCESS && active->completeOnSubmit)
                    active->counterValue = active->targetValue;
                return active->submitResult;
            };
            functions->vkGetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t* value) -> VkResult {
                ++active->queries;
                *value = active->counterValue;
                return active->queryResult;
            };
            functions->vkWaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo* wait, uint64_t timeout) -> VkResult {
                ++active->waits;
                active->waitTimeout = timeout;
                if (active->waitResult == VK_SUCCESS)
                    active->counterValue = *wait->pValues;
                return active->waitResult;
            };
            functions->vkFreeCommandBuffers = [](VkDevice, VkCommandPool, uint32_t count, const VkCommandBuffer*) { active->freedBuffers += count; };
            functions->vkDestroyCommandPool = [](VkDevice, VkCommandPool, const VkAllocationCallbacks*) { ++active->destroyedPools; };
            functions->vkDestroySemaphore   = [](VkDevice, VkSemaphore, const VkAllocationCallbacks*) { ++active->destroyedSemaphores; };
            return true;
        }

        VulkanQueue Queue() const
        {
            VulkanQueue queue{};
            queue.queue       = context.queue;
            queue.familyIndex = context.queueFamilyIndex;
            return queue;
        }
    };

    CommandPoolFixture* CommandPoolFixture::active = nullptr;

}  // namespace

UNIT_TEST_CASE(backend_vk, packed_10bit_format_roundtrip)
{
    static_assert(static_cast<uint32_t>(FFX_API_SURFACE_FORMAT_B10G10R10A2_UNORM) == static_cast<uint32_t>(FFX_SURFACE_FORMAT_B10G10R10A2_UNORM));
    struct FormatCase
    {
        const char*      name;
        VkFormat         vkFormat;
        uint32_t         apiFormat;
        FfxSurfaceFormat surfaceFormat;
    };
    const FormatCase formats[] = {
        {"R10G10B10A2_UNORM", VK_FORMAT_A2B10G10R10_UNORM_PACK32, FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM, FFX_SURFACE_FORMAT_R10G10B10A2_UNORM},
        {"B10G10R10A2_UNORM", VK_FORMAT_A2R10G10B10_UNORM_PACK32, FFX_API_SURFACE_FORMAT_B10G10R10A2_UNORM, FFX_SURFACE_FORMAT_B10G10R10A2_UNORM},
    };

    std::string failures;
    for (const auto& format : formats)
    {
        const auto check = [&](bool passed, const char* operation) {
            if (!passed)
                failures += std::string(format.name) + ": " + operation + "\n";
        };
        check(ffxApiGetSurfaceFormatVK(format.vkFormat) == format.apiFormat, "Vulkan to API format");
        check(ffxGetSurfaceFormatVK(format.vkFormat) == format.surfaceFormat, "Vulkan to host format");
        check(ffxGetVkFormatFromSurfaceFormat(format.surfaceFormat) == format.vkFormat, "host to Vulkan format");
        check(ffxGetVKUAVFormatFromSurfaceFormat(format.surfaceFormat) == format.vkFormat, "host to Vulkan UAV format");
        check(!ffxIsSurfaceFormatSRGB(format.surfaceFormat), "non-sRGB classification");
        check(std::strcmp(ffxGetSurfaceFormatName(format.surfaceFormat), format.name) == 0, "format name");
    }
    if (!failures.empty())
        UNIT_TEST_FAIL(failures);
    return true;
}

UNIT_TEST_CASE(backend_vk, submission_semaphores_inline_and_overflow)
{
    auto makeSemaphore = [](uint32_t index) { return reinterpret_cast<VkSemaphore>(static_cast<uintptr_t>(index)); };

    SubmissionSemaphores semaphores;
    UNIT_TEST_CHECK(semaphores.isEmpty() && semaphores.count == 0);
    UNIT_TEST_CHECK(semaphores.add(VK_NULL_HANDLE, 999));
    UNIT_TEST_CHECK(semaphores.isEmpty() && semaphores.count == 0);

    for (uint32_t i = 0; i < SubmissionSemaphores::Capacity; ++i)
        UNIT_TEST_CHECK(semaphores.add(makeSemaphore(i + 1), 100 + i));

    UNIT_TEST_CHECK(semaphores.count == SubmissionSemaphores::Capacity);
    UNIT_TEST_CHECK(!semaphores.add(makeSemaphore(SubmissionSemaphores::Capacity + 1), 999));
    UNIT_TEST_CHECK(semaphores.count == SubmissionSemaphores::Capacity);
    for (uint32_t i = 0; i < SubmissionSemaphores::Capacity; ++i)
    {
        UNIT_TEST_CHECK(semaphores.semaphoreData()[i] == makeSemaphore(i + 1));
        UNIT_TEST_CHECK(semaphores.valueData()[i] == 100 + i);
        UNIT_TEST_CHECK(semaphores.waitStageData()[i] == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    }

    semaphores.reset();
    UNIT_TEST_CHECK(semaphores.isEmpty() && semaphores.count == 0);
    UNIT_TEST_CHECK(semaphores.add(makeSemaphore(21), 201));
    UNIT_TEST_CHECK(semaphores.count == 1 && semaphores.semaphoreData()[0] == makeSemaphore(21) && semaphores.valueData()[0] == 201);

    // Synthesize distinct mock Vulkan handles from unique local stack addresses for registry testing.
    auto makeMockHandle = [](auto* tag) { return reinterpret_cast<VkQueue>(tag); };
    auto makeMockDevice = [](auto* tag) { return reinterpret_cast<VkDevice>(tag); };

    int         devTagA = 0, devTagB = 0, qTagA = 0, qTagB = 0, qTagStandalone = 0, qTagReplacement = 0;
    VkDevice    devA = makeMockDevice(&devTagA), devB = makeMockDevice(&devTagB);
    VkQueue     qA = makeMockHandle(&qTagA), qB = makeMockHandle(&qTagB);
    std::mutex* mtxA = &GetVkQueueSubmissionMutex(qA, devA);
    std::mutex* mtxB = &GetVkQueueSubmissionMutex(qB, devB);
    UNIT_TEST_CHECK(mtxA != mtxB && &GetVkQueueSubmissionMutex(qA, devB) == mtxA);

    VulkanQueue          standaloneQueue;
    SubmissionSemaphores emptyWait, emptySignal;
    VkQueue              qStandalone = makeMockHandle(&qTagStandalone);
    standaloneQueue.bind(devA, VkQueueInfoFFX{qStandalone, 0, [](uint32_t, const VkSubmitInfo*, VkFence) { return VK_SUCCESS; }});
    UNIT_TEST_CHECK(standaloneQueue.device == devA);
    standaloneQueue = VkQueueInfoFFX{qStandalone, 0, [](uint32_t, const VkSubmitInfo*, VkFence) { return VK_SUCCESS; }};
    UNIT_TEST_CHECK(standaloneQueue.device == VK_NULL_HANDLE);
    standaloneQueue.device = devA;
    UNIT_TEST_CHECK(standaloneQueue.submit(VK_NULL_HANDLE, emptyWait, emptySignal) == VK_SUCCESS);
    std::mutex* mtxStandalone = &GetVkQueueSubmissionMutex(qStandalone);

    ClearVkQueueSubmissionMutexes(devA);
    UNIT_TEST_CHECK(&GetVkQueueSubmissionMutex(qB) == mtxB);
    VkQueue qReplacement = makeMockHandle(&qTagReplacement);
    UNIT_TEST_CHECK(&GetVkQueueSubmissionMutex(qReplacement, devB) == mtxA || &GetVkQueueSubmissionMutex(qReplacement, devB) == mtxStandalone);
    ClearVkQueueSubmissionMutexes(devB);
    return true;
}

UNIT_TEST_CASE(backend_vk, command_pool_releases_unsubmitted_lists)
{
    CommandPoolFixture fixture;
    if (!fixture.Initialize())
        UNIT_TEST_FAIL("Command pool fixture: " + fixture.error);
    {
        VulkanCommandPool<1, 1> pool;
        for (uint32_t iteration = 0; iteration < 2; ++iteration)
        {
            auto* commands = pool.get(fixture.context.device, fixture.Queue(), "unsubmitted teardown");
            UNIT_TEST_CHECK(commands && commands->reset() != VK_NULL_HANDLE);
            UNIT_TEST_CHECK(!commands->available());
            UNIT_TEST_CHECK(pool.releaseAll(fixture.context.device, 0) == 1);
            UNIT_TEST_CHECK(pool.releaseAll(fixture.context.device, 0) == 0);
        }
    }
    UNIT_TEST_CHECK(fixture.freedBuffers == 2 && fixture.destroyedPools == 2 && fixture.destroyedSemaphores == 2);
    UNIT_TEST_CHECK(fixture.queries == 0 && fixture.waits == 0);
    return true;
}

UNIT_TEST_CASE(backend_vk, command_pool_releases_completed_submissions)
{
    CommandPoolFixture fixture;
    if (!fixture.Initialize())
        UNIT_TEST_FAIL("Command pool fixture: " + fixture.error);
    constexpr uint64_t releaseTimeoutNs = 1000000;
    for (uint32_t mode = 0; mode < 3; ++mode)
    {
        fixture.counterValue     = 0;
        fixture.completeOnSubmit = mode != 1;
        VulkanCommandPool<1, 1> pool;
        auto*                   commands = pool.get(fixture.context.device, fixture.Queue(), "submitted teardown");
        UNIT_TEST_CHECK(commands && commands->reset() != VK_NULL_HANDLE);
        SubmissionSemaphores waits;
        SubmissionSemaphores signals;
        const VkResult       result = mode == 0 ? commands->execute() : mode == 1 ? commands->execute(waits, signals) : commands->drop();
        UNIT_TEST_CHECK(result == VK_SUCCESS);
        UNIT_TEST_CHECK(pool.releaseAll(fixture.context.device, releaseTimeoutNs) == 1);
    }
    UNIT_TEST_CHECK(fixture.freedBuffers == 3 && fixture.destroyedPools == 3 && fixture.destroyedSemaphores == 3);
    UNIT_TEST_CHECK(fixture.waits == 1 && fixture.waitTimeout <= releaseTimeoutNs);
    return true;
}

UNIT_TEST_CASE(backend_vk, command_pool_teardown_failure_paths)
{
    enum class Failure
    {
        End,
        Submit,
        SubmitThenIdle,
        Query,
        Timeout,
        MissingDispatch,
        WrongDevice,
        DestructorFallback,
    };
    constexpr uint64_t releaseTimeoutNs = 1000000;
    for (const auto failure : {Failure::End,
                               Failure::Submit,
                               Failure::SubmitThenIdle,
                               Failure::Query,
                               Failure::Timeout,
                               Failure::MissingDispatch,
                               Failure::WrongDevice,
                               Failure::DestructorFallback})
    {
        CommandPoolFixture fixture;
        if (!fixture.Initialize())
            UNIT_TEST_FAIL("Command pool fixture: " + fixture.error);
        {
            VulkanCommandPool<1, 1> pool;
            auto*                   commands = pool.get(fixture.context.device, fixture.Queue(), "failed teardown");
            UNIT_TEST_CHECK(commands && commands->reset() != VK_NULL_HANDLE);
            fixture.completeOnSubmit = false;
            if (failure == Failure::End)
                fixture.endResult = VK_ERROR_OUT_OF_HOST_MEMORY;
            if (failure == Failure::Submit)
                fixture.submitResult = VK_ERROR_DEVICE_LOST;
            if (failure == Failure::SubmitThenIdle)
                fixture.submitResult = VK_ERROR_OUT_OF_HOST_MEMORY;
            if (failure == Failure::Query)
                fixture.queryResult = VK_ERROR_DEVICE_LOST;
            if (failure == Failure::Timeout)
                fixture.waitResult = VK_TIMEOUT;
            if (failure != Failure::WrongDevice && failure != Failure::DestructorFallback)
            {
                const VkResult result = commands->execute();
                UNIT_TEST_CHECK(result == (failure == Failure::End ? fixture.endResult : fixture.submitResult));
            }
            if (failure == Failure::MissingDispatch)
                fixture.functions->vkGetSemaphoreCounterValue = nullptr;
            if (failure != Failure::DestructorFallback)
            {
                const VkDevice device = failure == Failure::WrongDevice ? VK_NULL_HANDLE : fixture.context.device;
                const bool     idle   = failure == Failure::SubmitThenIdle;
                if (idle)
                    UNIT_TEST_CHECK(vkDeviceWaitIdle(device) == VK_SUCCESS);
                UNIT_TEST_CHECK(pool.releaseAll(device, releaseTimeoutNs, idle) == (failure == Failure::End || idle ? 1u : 0u));
                UNIT_TEST_CHECK(pool.releaseAll(device, releaseTimeoutNs) == 0);
            }
        }
        const uint32_t released = failure == Failure::End || failure == Failure::SubmitThenIdle ? 1 : 0;
        UNIT_TEST_CHECK(fixture.freedBuffers == released && fixture.destroyedPools == released && fixture.destroyedSemaphores == released);
        UNIT_TEST_CHECK(fixture.waits == (failure == Failure::Timeout ? 1u : 0u));
        if (failure == Failure::Timeout)
            UNIT_TEST_CHECK(fixture.waitTimeout <= releaseTimeoutNs);
    }
    return true;
}

namespace
{
    struct SwapchainTeardownFixture
    {
        struct SemaphoreState
        {
            bool     isTimeline   = false;
            uint64_t currentValue = 0;
            uint64_t targetValue  = 0;
        };

        static SwapchainTeardownFixture* active;
        unit_test::vk::VulkanContext     context{};
        VkFunctionTable                  saved{};
        VkFunctionTable*                 functions = nullptr;
        std::string                      error;

        struct SubmittedImageBarrier
        {
            VkQueue              queue = VK_NULL_HANDLE;
            VkImageMemoryBarrier barrier{};
        };

        uintptr_t fakeGameQueueTag    = 0x101;
        uintptr_t fakeInterpQueueTag  = 0x151;
        uintptr_t fakePresentQueueTag = 0x202;
        uintptr_t fakeSurfaceTag      = 0x303;
        uintptr_t nextHandle          = 0x1000;

        uint32_t configuredQueueFamilyCount = 1;

        std::mutex                                                             mutex;
        std::condition_variable                                                cv;
        std::unordered_map<VkSemaphore, SemaphoreState>                        liveSemaphores;
        std::unordered_set<VkSwapchainKHR>                                     liveSwapchains;
        std::unordered_set<VkImage>                                            liveImages;
        std::unordered_set<VkDeviceMemory>                                     liveMemories;
        std::unordered_set<VkCommandPool>                                      liveCommandPools;
        std::unordered_set<VkCommandBuffer>                                    liveCommandBuffers;
        std::unordered_map<VkCommandPool, std::vector<VkCommandBuffer>>        poolCommandBuffers;
        std::unordered_map<VkCommandBuffer, std::vector<VkImageMemoryBarrier>> recordedImageBarriers;
        std::vector<SubmittedImageBarrier>                                     submittedImageBarriers;
        std::unordered_set<VkCommandBuffer>                                    uiCopyCommandBuffers;
        std::unordered_set<VkSemaphore>                                        presentQueueSignaledTimelines;
        std::unordered_set<VkSemaphore>                                        consumedWaitSemaphores;
        std::array<VkImage, 3>                                                 wsiSwapchainImages{};
        uint32_t                                                               nextAcquireIndex = 0;

        bool        delayWorkerAcquireUntilInitialDrain = false;
        bool        workerEnteredAcquire                = false;
        bool        initialDrainTimedOut                = false;
        bool        workerSubmittedAfterInitialDrain    = false;
        bool        workerPresentedAfterInitialDrain    = false;
        bool        queueWaitIdleAfterWorkerPresent     = false;
        bool        deviceWaitIdleAfterWorkerPresent    = false;
        bool        teardownStarted                     = false;
        bool        finalDeviceIdleCompleted            = false;
        bool        holdPresentQueueTimelineSignal      = false;
        uint32_t    presentCalls                        = 0;
        uint32_t    presentFenceCalls                   = 0;
        VkFence     lastPresentFence                    = VK_NULL_HANDLE;
        uint32_t    destroysBeforeFinalDeviceIdle       = 0;
        uint32_t    invalidHandleAccesses               = 0;
        uint32_t    uiCopySubmitWaitsOnPresentTimeline  = 0;
        uint32_t    hostWaitsOnPresentQueueTimeline     = 0;
        VkSemaphore compositionSemaphore                = VK_NULL_HANDLE;
        VkSemaphore lastHostWaitPresentSemaphore        = VK_NULL_HANDLE;
        uint64_t    lastHostWaitPresentValue            = 0;
        uint32_t    uiCopyCmdCount                      = 0;
        uint32_t    presentCallbackWithUiCount          = 0;
        uint32_t    presentCallbackWithEmptyUiCount     = 0;

        ~SwapchainTeardownFixture()
        {
            ClearVkQueueSubmissionMutexes(context.device);
            if (functions)
                *functions = saved;
            active = nullptr;
            unit_test::vk::DestroyVulkanContext(context);
        }

        template <typename HandleT>
        HandleT NextHandleLocked()
        {
            return reinterpret_cast<HandleT>(nextHandle++);
        }

        void RecordDestroyLocked(bool valid)
        {
            if (!valid)
                ++invalidHandleAccesses;
            if (teardownStarted && !finalDeviceIdleCompleted)
                ++destroysBeforeFinalDeviceIdle;
        }

        size_t TotalLiveGpuObjects()
        {
            std::lock_guard<std::mutex> lock(mutex);
            return liveSemaphores.size() + liveSwapchains.size() + liveImages.size() + liveMemories.size() + liveCommandPools.size() +
                   liveCommandBuffers.size();
        }

        bool Initialize()
        {
            if (!unit_test::vk::InitializeVulkanContext(context, &error) || !InitVulkanWrapper(MakeDeviceContext(context)))
                return false;

            active    = this;
            functions = &const_cast<VkFunctionTable&>(FiVulkanWrapper());
            saved     = *functions;

            for (auto& img : wsiSwapchainImages)
                img = reinterpret_cast<VkImage>(nextHandle++);

            functions->vkGetDeviceProcAddr                      = [](VkDevice, const char*) -> PFN_vkVoidFunction { return nullptr; };
            functions->vkGetPhysicalDeviceQueueFamilyProperties = [](VkPhysicalDevice, uint32_t* count, VkQueueFamilyProperties* props) {
                constexpr uint32_t computeOnlyFamilyIndex = 2u;
                const uint32_t     familyCount            = active ? active->configuredQueueFamilyCount : 1u;
                if (!props)
                {
                    *count = familyCount;
                    return;
                }
                const uint32_t toWrite = (*count < familyCount) ? *count : familyCount;
                for (uint32_t i = 0; i < toWrite; ++i)
                {
                    props[i]            = {};
                    props[i].queueFlags = (i == computeOnlyFamilyIndex) ? (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)
                                                                        : (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT);
                    props[i].queueCount         = 2;
                    props[i].timestampValidBits = 64;
                }
                *count = toWrite;
            };
            functions->vkGetPhysicalDeviceSurfaceSupportKHR = [](VkPhysicalDevice, uint32_t, VkSurfaceKHR, VkBool32* supported) -> VkResult {
                *supported = VK_TRUE;
                return VK_SUCCESS;
            };
            functions->vkGetPhysicalDeviceMemoryProperties = [](VkPhysicalDevice, VkPhysicalDeviceMemoryProperties* props) {
                *props                              = {};
                props->memoryTypeCount              = 1;
                props->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
                props->memoryTypes[0].heapIndex     = 0;
                props->memoryHeapCount              = 1;
                props->memoryHeaps[0].size          = 256ull * 1024ull * 1024ull;
                props->memoryHeaps[0].flags         = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
            };
            functions->vkCreateSwapchainKHR = [](VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR* out) -> VkResult {
                std::lock_guard<std::mutex> lock(active->mutex);
                *out = active->NextHandleLocked<VkSwapchainKHR>();
                active->liveSwapchains.insert(*out);
                return VK_SUCCESS;
            };
            functions->vkDestroySwapchainKHR = [](VkDevice, VkSwapchainKHR swapchain, const VkAllocationCallbacks*) {
                std::lock_guard<std::mutex> lock(active->mutex);
                active->RecordDestroyLocked(active->liveSwapchains.erase(swapchain) == 1);
            };
            functions->vkGetSwapchainImagesKHR = [](VkDevice, VkSwapchainKHR swapchain, uint32_t* count, VkImage* images) -> VkResult {
                std::lock_guard<std::mutex> lock(active->mutex);
                if (active->liveSwapchains.count(swapchain) == 0)
                {
                    ++active->invalidHandleAccesses;
                    return VK_ERROR_SURFACE_LOST_KHR;
                }
                const uint32_t imageCount = static_cast<uint32_t>(active->wsiSwapchainImages.size());
                if (!images)
                {
                    *count = imageCount;
                    return VK_SUCCESS;
                }
                const uint32_t toCopy = (*count < imageCount) ? *count : imageCount;
                for (uint32_t i = 0; i < toCopy; ++i)
                    images[i] = active->wsiSwapchainImages[i];
                *count = toCopy;
                return toCopy == imageCount ? VK_SUCCESS : VK_INCOMPLETE;
            };
            functions->vkAcquireNextImageKHR =
                [](VkDevice, VkSwapchainKHR swapchain, uint64_t, VkSemaphore semaphore, VkFence, uint32_t* imageIndex) -> VkResult {
                std::unique_lock<std::mutex> lock(active->mutex);
                if (active->liveSwapchains.count(swapchain) == 0 || (semaphore != VK_NULL_HANDLE && active->liveSemaphores.count(semaphore) == 0))
                {
                    ++active->invalidHandleAccesses;
                    return VK_ERROR_SURFACE_LOST_KHR;
                }
                if (active->delayWorkerAcquireUntilInitialDrain)
                {
                    active->workerEnteredAcquire = true;
                    active->cv.notify_all();
                    active->cv.wait_for(lock, std::chrono::seconds(2), [] { return active->initialDrainTimedOut; });
                    active->delayWorkerAcquireUntilInitialDrain = false;
                    lock.unlock();
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    lock.lock();
                    if (active->liveSwapchains.count(swapchain) == 0)
                        ++active->invalidHandleAccesses;
                }
                *imageIndex              = active->nextAcquireIndex;
                active->nextAcquireIndex = (active->nextAcquireIndex + 1) % static_cast<uint32_t>(active->wsiSwapchainImages.size());
                return VK_SUCCESS;
            };
            functions->vkCreateImage = [](VkDevice, const VkImageCreateInfo*, const VkAllocationCallbacks*, VkImage* out) -> VkResult {
                std::lock_guard<std::mutex> lock(active->mutex);
                *out = active->NextHandleLocked<VkImage>();
                active->liveImages.insert(*out);
                return VK_SUCCESS;
            };
            functions->vkDestroyImage = [](VkDevice, VkImage image, const VkAllocationCallbacks*) {
                std::lock_guard<std::mutex> lock(active->mutex);
                active->RecordDestroyLocked(active->liveImages.erase(image) == 1);
            };
            functions->vkGetImageMemoryRequirements = [](VkDevice, VkImage, VkMemoryRequirements* req) {
                *req                = {};
                req->size           = 4096;
                req->alignment      = 256;
                req->memoryTypeBits = 1u;
            };
            functions->vkAllocateMemory = [](VkDevice, const VkMemoryAllocateInfo*, const VkAllocationCallbacks*, VkDeviceMemory* out) -> VkResult {
                std::lock_guard<std::mutex> lock(active->mutex);
                *out = active->NextHandleLocked<VkDeviceMemory>();
                active->liveMemories.insert(*out);
                return VK_SUCCESS;
            };
            functions->vkFreeMemory = [](VkDevice, VkDeviceMemory memory, const VkAllocationCallbacks*) {
                std::lock_guard<std::mutex> lock(active->mutex);
                active->RecordDestroyLocked(active->liveMemories.erase(memory) == 1);
            };
            functions->vkBindImageMemory = [](VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) -> VkResult { return VK_SUCCESS; };

            functions->vkCreateCommandPool = [](VkDevice, const VkCommandPoolCreateInfo*, const VkAllocationCallbacks*, VkCommandPool* out) -> VkResult {
                std::lock_guard<std::mutex> lock(active->mutex);
                *out = active->NextHandleLocked<VkCommandPool>();
                active->liveCommandPools.insert(*out);
                return VK_SUCCESS;
            };
            functions->vkDestroyCommandPool = [](VkDevice, VkCommandPool pool, const VkAllocationCallbacks*) {
                std::lock_guard<std::mutex> lock(active->mutex);
                active->poolCommandBuffers.erase(pool);
                active->RecordDestroyLocked(active->liveCommandPools.erase(pool) == 1);
            };
            functions->vkResetCommandPool = [](VkDevice, VkCommandPool pool, VkCommandPoolResetFlags) -> VkResult {
                std::lock_guard<std::mutex> lock(active->mutex);
                const auto                  it = active->poolCommandBuffers.find(pool);
                if (it != active->poolCommandBuffers.end())
                {
                    for (VkCommandBuffer cmd : it->second)
                        active->recordedImageBarriers[cmd].clear();
                }
                return VK_SUCCESS;
            };
            functions->vkAllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* out) -> VkResult {
                std::lock_guard<std::mutex> lock(active->mutex);
                for (uint32_t i = 0; i < info->commandBufferCount; ++i)
                {
                    out[i] = active->NextHandleLocked<VkCommandBuffer>();
                    active->liveCommandBuffers.insert(out[i]);
                    active->poolCommandBuffers[info->commandPool].push_back(out[i]);
                    active->recordedImageBarriers[out[i]].clear();
                }
                return VK_SUCCESS;
            };
            functions->vkFreeCommandBuffers = [](VkDevice, VkCommandPool, uint32_t count, const VkCommandBuffer* buffers) {
                std::lock_guard<std::mutex> lock(active->mutex);
                for (uint32_t i = 0; i < count; ++i)
                {
                    active->recordedImageBarriers.erase(buffers[i]);
                    active->RecordDestroyLocked(active->liveCommandBuffers.erase(buffers[i]) == 1);
                }
            };
            functions->vkResetCommandBuffer = [](VkCommandBuffer cmd, VkCommandBufferResetFlags) -> VkResult {
                std::lock_guard<std::mutex> lock(active->mutex);
                active->recordedImageBarriers[cmd].clear();
                return VK_SUCCESS;
            };
            functions->vkBeginCommandBuffer = [](VkCommandBuffer cmd, const VkCommandBufferBeginInfo*) -> VkResult {
                std::lock_guard<std::mutex> lock(active->mutex);
                active->recordedImageBarriers[cmd].clear();
                return VK_SUCCESS;
            };
            functions->vkEndCommandBuffer   = [](VkCommandBuffer) -> VkResult { return VK_SUCCESS; };
            functions->vkCmdPipelineBarrier = [](VkCommandBuffer cmd,
                                                 VkPipelineStageFlags,
                                                 VkPipelineStageFlags,
                                                 VkDependencyFlags,
                                                 uint32_t,
                                                 const VkMemoryBarrier*,
                                                 uint32_t,
                                                 const VkBufferMemoryBarrier*,
                                                 uint32_t                    imageBarrierCount,
                                                 const VkImageMemoryBarrier* imageBarriers) {
                std::lock_guard<std::mutex> lock(active->mutex);
                auto&                       recorded = active->recordedImageBarriers[cmd];
                for (uint32_t i = 0; i < imageBarrierCount; ++i)
                    recorded.push_back(imageBarriers[i]);
            };
            functions->vkCmdCopyImage = [](VkCommandBuffer cmd, VkImage, VkImageLayout, VkImage, VkImageLayout, uint32_t, const VkImageCopy*) {
                std::lock_guard<std::mutex> lock(active->mutex);
                active->uiCopyCommandBuffers.insert(cmd);
                ++active->uiCopyCmdCount;
            };

            functions->vkSetDebugUtilsObjectNameEXT = [](VkDevice, const VkDebugUtilsObjectNameInfoEXT* info) -> VkResult {
                if (active && info && info->objectType == VK_OBJECT_TYPE_SEMAPHORE && info->pObjectName &&
                    std::strcmp(info->pObjectName, "AMD FSR CompositionSemaphore") == 0)
                {
                    std::lock_guard<std::mutex> lock(active->mutex);
                    active->compositionSemaphore = reinterpret_cast<VkSemaphore>(static_cast<uintptr_t>(info->objectHandle));
                }
                return VK_SUCCESS;
            };
            functions->vkGetDeviceProcAddr = [](VkDevice device, const char* name) -> PFN_vkVoidFunction {
                if (active && name && std::strcmp(name, "vkSetDebugUtilsObjectNameEXT") == 0)
                    return reinterpret_cast<PFN_vkVoidFunction>(active->functions->vkSetDebugUtilsObjectNameEXT);
                return (active && active->saved.vkGetDeviceProcAddr) ? active->saved.vkGetDeviceProcAddr(device, name) : nullptr;
            };
            functions->vkCreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo* info, const VkAllocationCallbacks*, VkSemaphore* out) -> VkResult {
                std::lock_guard<std::mutex> lock(active->mutex);
                SemaphoreState              state{};
                for (const auto* node = static_cast<const VkBaseInStructure*>(info->pNext); node; node = node->pNext)
                {
                    if (node->sType == VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO)
                    {
                        const auto* typeInfo = reinterpret_cast<const VkSemaphoreTypeCreateInfo*>(node);
                        state.isTimeline     = (typeInfo->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE);
                        state.currentValue   = typeInfo->initialValue;
                        state.targetValue    = typeInfo->initialValue;
                    }
                }
                *out = active->NextHandleLocked<VkSemaphore>();
                active->liveSemaphores.emplace(*out, state);
                return VK_SUCCESS;
            };
            functions->vkDestroySemaphore = [](VkDevice, VkSemaphore semaphore, const VkAllocationCallbacks*) {
                std::lock_guard<std::mutex> lock(active->mutex);
                active->RecordDestroyLocked(active->liveSemaphores.erase(semaphore) == 1);
            };
            functions->vkGetSemaphoreCounterValue = [](VkDevice, VkSemaphore semaphore, uint64_t* value) -> VkResult {
                std::lock_guard<std::mutex> lock(active->mutex);
                const auto                  it = active->liveSemaphores.find(semaphore);
                if (it == active->liveSemaphores.end())
                {
                    ++active->invalidHandleAccesses;
                    return VK_ERROR_DEVICE_LOST;
                }
                *value = it->second.currentValue;
                return VK_SUCCESS;
            };
            functions->vkWaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo* waitInfo, uint64_t timeout) -> VkResult {
                std::unique_lock<std::mutex> lock(active->mutex);
                auto                         allSignaled = [&]() {
                    for (uint32_t i = 0; i < waitInfo->semaphoreCount; ++i)
                    {
                        const auto it = active->liveSemaphores.find(waitInfo->pSemaphores[i]);
                        if (it == active->liveSemaphores.end())
                        {
                            ++active->invalidHandleAccesses;
                            return false;
                        }
                        if (it->second.currentValue < waitInfo->pValues[i])
                            return false;
                    }
                    return true;
                };
                if (allSignaled())
                    return VK_SUCCESS;

                bool waitedOnPresentTimeline = false;
                for (uint32_t i = 0; i < waitInfo->semaphoreCount; ++i)
                {
                    if (active->presentQueueSignaledTimelines.count(waitInfo->pSemaphores[i]) > 0)
                    {
                        ++active->hostWaitsOnPresentQueueTimeline;
                        active->lastHostWaitPresentSemaphore = waitInfo->pSemaphores[i];
                        active->lastHostWaitPresentValue     = waitInfo->pValues[i];
                        waitedOnPresentTimeline              = true;
                    }
                }
                if (waitedOnPresentTimeline)
                    active->cv.notify_all();

                if (timeout < UINT64_MAX && active->delayWorkerAcquireUntilInitialDrain)
                {
                    active->initialDrainTimedOut = true;
                    active->cv.notify_all();
                    return VK_TIMEOUT;
                }

                const auto waitDuration = (timeout == UINT64_MAX) ? std::chrono::nanoseconds(std::chrono::seconds(2))
                                                                  : std::chrono::nanoseconds((std::min)(timeout, uint64_t{200000000}));
                return active->cv.wait_for(lock, waitDuration, allSignaled) ? VK_SUCCESS : VK_TIMEOUT;
            };
            functions->vkQueueSubmit = [](VkQueue queue, uint32_t submitCount, const VkSubmitInfo* submits, VkFence) -> VkResult {
                std::lock_guard<std::mutex> lock(active->mutex);
                if (active->initialDrainTimedOut)
                    active->workerSubmittedAfterInitialDrain = true;

                const bool isGameQueue    = (queue == reinterpret_cast<VkQueue>(&active->fakeGameQueueTag));
                const bool isPresentQueue = (queue == reinterpret_cast<VkQueue>(&active->fakePresentQueueTag));

                for (uint32_t s = 0; s < submitCount; ++s)
                {
                    bool submitContainsUiCopy = false;
                    for (uint32_t b = 0; b < submits[s].commandBufferCount; ++b)
                    {
                        const VkCommandBuffer cmd = submits[s].pCommandBuffers[b];
                        if (active->liveCommandBuffers.count(cmd) == 0)
                            ++active->invalidHandleAccesses;
                        if (active->uiCopyCommandBuffers.erase(cmd) > 0)
                            submitContainsUiCopy = true;
                        const auto barrierIt = active->recordedImageBarriers.find(cmd);
                        if (barrierIt != active->recordedImageBarriers.end())
                        {
                            for (const auto& barrier : barrierIt->second)
                                active->submittedImageBarriers.push_back({queue, barrier});
                        }
                    }
                    const VkTimelineSemaphoreSubmitInfo* timeline = nullptr;
                    for (const auto* node = static_cast<const VkBaseInStructure*>(submits[s].pNext); node; node = node->pNext)
                    {
                        if (node->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO)
                            timeline = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(node);
                    }
                    for (uint32_t w = 0; w < submits[s].waitSemaphoreCount; ++w)
                    {
                        if (active->liveSemaphores.count(submits[s].pWaitSemaphores[w]) == 0)
                            ++active->invalidHandleAccesses;
                        active->consumedWaitSemaphores.insert(submits[s].pWaitSemaphores[w]);
                        if (isGameQueue && submitContainsUiCopy && active->presentQueueSignaledTimelines.count(submits[s].pWaitSemaphores[w]) > 0)
                            ++active->uiCopySubmitWaitsOnPresentTimeline;
                    }
                    for (uint32_t i = 0; i < submits[s].signalSemaphoreCount; ++i)
                    {
                        const auto it = active->liveSemaphores.find(submits[s].pSignalSemaphores[i]);
                        if (it == active->liveSemaphores.end())
                        {
                            ++active->invalidHandleAccesses;
                            continue;
                        }
                        if (it->second.isTimeline && timeline && i < timeline->signalSemaphoreValueCount)
                        {
                            if (isPresentQueue)
                                active->presentQueueSignaledTimelines.insert(submits[s].pSignalSemaphores[i]);
                            const uint64_t signalVal = timeline->pSignalSemaphoreValues[i];
                            if (signalVal > it->second.targetValue)
                                it->second.targetValue = signalVal;
                            if (!(isPresentQueue && active->holdPresentQueueTimelineSignal) && signalVal > it->second.currentValue)
                                it->second.currentValue = signalVal;
                        }
                    }
                }
                active->cv.notify_all();
                return VK_SUCCESS;
            };
            functions->vkQueuePresentKHR = [](VkQueue, const VkPresentInfoKHR* info) -> VkResult {
                std::lock_guard<std::mutex> lock(active->mutex);
                for (uint32_t i = 0; i < info->swapchainCount; ++i)
                {
                    if (active->liveSwapchains.count(info->pSwapchains[i]) == 0)
                        ++active->invalidHandleAccesses;
                }
                for (uint32_t i = 0; i < info->waitSemaphoreCount; ++i)
                {
                    if (active->liveSemaphores.count(info->pWaitSemaphores[i]) == 0)
                        ++active->invalidHandleAccesses;
                }
                for (const auto* node = static_cast<const VkBaseInStructure*>(info->pNext); node; node = node->pNext)
                {
                    if (node->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT)
                    {
                        // Vulkan pNext structure dispatch after matching sType.
                        const auto* fenceInfo = reinterpret_cast<const VkSwapchainPresentFenceInfoEXT*>(node);
                        if (fenceInfo->swapchainCount == 1 && fenceInfo->pFences != nullptr && fenceInfo->pFences[0] != VK_NULL_HANDLE)
                        {
                            active->lastPresentFence = fenceInfo->pFences[0];
                            ++active->presentFenceCalls;
                        }
                    }
                }
                if (active->initialDrainTimedOut)
                    active->workerPresentedAfterInitialDrain = true;
                ++active->presentCalls;
                if (info->pResults)
                {
                    for (uint32_t i = 0; i < info->swapchainCount; ++i)
                        info->pResults[i] = VK_SUCCESS;
                }
                active->cv.notify_all();
                return VK_SUCCESS;
            };
            functions->vkQueueWaitIdle = [](VkQueue) -> VkResult {
                std::lock_guard<std::mutex> lock(active->mutex);
                if (active->workerPresentedAfterInitialDrain)
                    active->queueWaitIdleAfterWorkerPresent = true;
                return VK_SUCCESS;
            };
            functions->vkDeviceWaitIdle = [](VkDevice) -> VkResult {
                std::lock_guard<std::mutex> lock(active->mutex);
                if (active->workerPresentedAfterInitialDrain)
                    active->deviceWaitIdleAfterWorkerPresent = true;
                active->finalDeviceIdleCompleted = true;
                for (auto& [semaphore, state] : active->liveSemaphores)
                {
                    (void)semaphore;
                    if (state.isTimeline && state.targetValue > state.currentValue)
                        state.currentValue = state.targetValue;
                }
                active->cv.notify_all();
                return VK_SUCCESS;
            };
            return true;
        }

        bool InitSwapchainAndEnableFg(FrameInterpolationSwapChainVK& swapchain)
        {
            VkSwapchainCreateInfoKHR createInfo{};
            createInfo.sType            = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
            createInfo.surface          = reinterpret_cast<VkSurfaceKHR>(&fakeSurfaceTag);
            createInfo.minImageCount    = 3;
            createInfo.imageFormat      = VK_FORMAT_R8G8B8A8_UNORM;
            createInfo.imageColorSpace  = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
            createInfo.imageExtent      = {64, 64};
            createInfo.imageArrayLayers = 1;
            createInfo.imageUsage       = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            createInfo.preTransform     = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
            createInfo.compositeAlpha   = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
            createInfo.presentMode      = VK_PRESENT_MODE_FIFO_KHR;
            createInfo.clipped          = VK_TRUE;

            VkFrameInterpolationInfoFFX fiInfo{};
            fiInfo.device            = context.device;
            fiInfo.physicalDevice    = context.physicalDevice;
            fiInfo.gameQueue         = {reinterpret_cast<VkQueue>(&fakeGameQueueTag), 0, nullptr};
            fiInfo.asyncComputeQueue = {reinterpret_cast<VkQueue>(&fakeGameQueueTag), 0, nullptr};
            fiInfo.presentQueue      = {reinterpret_cast<VkQueue>(&fakePresentQueueTag), 0, nullptr};
            fiInfo.imageAcquireQueue = {reinterpret_cast<VkQueue>(&fakePresentQueueTag), 0, nullptr};
            fiInfo.compositionMode   = VK_COMPOSITION_MODE_PRESENT_QUEUE_FFX;

            if (swapchain.init(&createInfo, &fiInfo) != VK_SUCCESS)
                return false;

            FfxFrameGenerationConfig config{};
            config.swapChain              = reinterpret_cast<FfxSwapchain>(&swapchain);
            config.frameGenerationEnabled = true;
            config.presentCallback        = [](const FfxPresentCallbackDescription* desc, void*) -> FfxErrorCode {
                if (active && desc)
                {
                    std::lock_guard<std::mutex> lock(active->mutex);
                    if (desc->currentUI.resource != nullptr)
                        ++active->presentCallbackWithUiCount;
                    else
                        ++active->presentCallbackWithEmptyUiCount;
                    active->cv.notify_all();
                }
                return FFX_OK;
            };
            config.frameGenerationCallback = [](const FfxFrameGenerationDispatchDescription*, void*) -> FfxErrorCode { return FFX_OK; };
            swapchain.setFrameGenerationConfig(&config);
            return true;
        }

        bool SubmitOneFrame(FrameInterpolationSwapChainVK& swapchain)
        {
            VkSemaphoreCreateInfo semInfo{};
            semInfo.sType      = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            VkSemaphore appSem = VK_NULL_HANDLE;
            if (FiVulkanWrapper().vkCreateSemaphore(context.device, &semInfo, nullptr, &appSem) != VK_SUCCESS)
                return false;

            uint32_t       imageIndex = 0;
            const VkResult acqRes     = swapchain.acquireNextImage(context.device, VK_NULL_HANDLE, UINT64_MAX, appSem, VK_NULL_HANDLE, &imageIndex);

            VkSwapchainKHR   fakeSc = reinterpret_cast<VkSwapchainKHR>(&swapchain);
            VkPresentInfoKHR presentInfo{};
            presentInfo.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
            presentInfo.waitSemaphoreCount = 1;
            presentInfo.pWaitSemaphores    = &appSem;
            presentInfo.swapchainCount     = 1;
            presentInfo.pSwapchains        = &fakeSc;
            presentInfo.pImageIndices      = &imageIndex;

            const VkResult presRes = (acqRes == VK_SUCCESS) ? swapchain.queuePresent(reinterpret_cast<VkQueue>(&fakePresentQueueTag), &presentInfo) : acqRes;

            {
                std::lock_guard<std::mutex> lock(mutex);
                liveSemaphores.erase(appSem);
            }
            return acqRes == VK_SUCCESS && (presRes == VK_SUCCESS || presRes == VK_SUBOPTIMAL_KHR);
        }
    };

    SwapchainTeardownFixture* SwapchainTeardownFixture::active = nullptr;
}  // namespace

UNIT_TEST_CASE(backend_vk, swapchain_teardown_drains_delayed_worker_submission)
{
    SwapchainTeardownFixture fixture;
    if (!fixture.Initialize())
        UNIT_TEST_FAIL("Swapchain teardown fixture: " + fixture.error);

    {
        FrameInterpolationSwapChainVK swapchain;
        UNIT_TEST_CHECK(fixture.InitSwapchainAndEnableFg(swapchain));

        {
            std::lock_guard<std::mutex> lock(fixture.mutex);
            fixture.delayWorkerAcquireUntilInitialDrain = true;
        }

        UNIT_TEST_CHECK(fixture.SubmitOneFrame(swapchain));

        {
            std::unique_lock<std::mutex> lock(fixture.mutex);
            UNIT_TEST_CHECK(fixture.cv.wait_for(lock, std::chrono::seconds(2), [&] { return fixture.workerEnteredAcquire; }));
            fixture.teardownStarted = true;
        }

        swapchain.destroySwapchain(fixture.context.device, nullptr);
    }

    UNIT_TEST_CHECK(fixture.initialDrainTimedOut);
    UNIT_TEST_CHECK(fixture.workerSubmittedAfterInitialDrain);
    UNIT_TEST_CHECK(fixture.workerPresentedAfterInitialDrain);
    UNIT_TEST_CHECK(fixture.queueWaitIdleAfterWorkerPresent);
    UNIT_TEST_CHECK(fixture.deviceWaitIdleAfterWorkerPresent);
    UNIT_TEST_CHECK(fixture.destroysBeforeFinalDeviceIdle == 0);
    UNIT_TEST_CHECK(fixture.invalidHandleAccesses == 0);
    UNIT_TEST_CHECK(fixture.TotalLiveGpuObjects() == 0);
    return true;
}

UNIT_TEST_CASE(backend_vk, queue_present_warns_on_pnext_and_bounds_wait_semaphores)
{
    SwapchainTeardownFixture fixture;
    if (!fixture.Initialize())
        UNIT_TEST_FAIL("Swapchain teardown fixture: " + fixture.error);

    FrameInterpolationSwapChainVK swapchain;
    UNIT_TEST_CHECK(fixture.InitSwapchainAndEnableFg(swapchain));

    // FI swapchain handle and mock present queue use object/tag addresses per SDK convention.
    VkSwapchainKHR        fakeSc = reinterpret_cast<VkSwapchainKHR>(&swapchain);
    VkQueue               queue  = reinterpret_cast<VkQueue>(&fixture.fakePresentQueueTag);
    VkSemaphoreCreateInfo semInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};

    uint32_t         imgIdx = 0;
    VkResult         outRes = VK_SUCCESS;
    VkPresentInfoKHR badPresent{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 0, nullptr, 0, &fakeSc, &imgIdx, &outRes};
    UNIT_TEST_CHECK(swapchain.queuePresent(queue, &badPresent) == VK_ERROR_OUT_OF_HOST_MEMORY);

    badPresent.swapchainCount = 1;
    badPresent.pImageIndices  = nullptr;
    outRes                    = VK_SUCCESS;
    UNIT_TEST_CHECK(swapchain.queuePresent(queue, &badPresent) == VK_ERROR_OUT_OF_HOST_MEMORY && outRes == VK_ERROR_OUT_OF_HOST_MEMORY);

    badPresent.pImageIndices      = &imgIdx;
    badPresent.waitSemaphoreCount = 1;
    badPresent.pWaitSemaphores    = nullptr;
    outRes                        = VK_SUCCESS;
    UNIT_TEST_CHECK(swapchain.queuePresent(queue, &badPresent) == VK_ERROR_OUT_OF_HOST_MEMORY && outRes == VK_ERROR_OUT_OF_HOST_MEMORY);

    VkSemaphore appSem = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(FiVulkanWrapper().vkCreateSemaphore(fixture.context.device, &semInfo, nullptr, &appSem) == VK_SUCCESS);
    UNIT_TEST_CHECK(swapchain.acquireNextImage(fixture.context.device, VK_NULL_HANDLE, UINT64_MAX, appSem, VK_NULL_HANDLE, &imgIdx) == VK_SUCCESS);

    outRes = VK_NOT_READY;
    VkBaseInStructure extNode{VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE, nullptr};
    VkPresentInfoKHR  presentInfo{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, &extNode, 1, &appSem, 1, &fakeSc, &imgIdx, &outRes};
    UNIT_TEST_CHECK(swapchain.queuePresent(queue, &presentInfo) == VK_SUCCESS && outRes == VK_SUCCESS);
    FiVulkanWrapper().vkDestroySemaphore(fixture.context.device, appSem, nullptr);

    // Verify VkSwapchainPresentFenceInfoEXT (even in a cyclic pNext chain) forces 1:1 passthrough and forwards the fence.
    VkFenceCreateInfo fenceCreateInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence           presentFence = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(vkCreateFence(fixture.context.device, &fenceCreateInfo, nullptr, &presentFence) == VK_SUCCESS);
    VkSemaphore fenceWaitSem = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(FiVulkanWrapper().vkCreateSemaphore(fixture.context.device, &semInfo, nullptr, &fenceWaitSem) == VK_SUCCESS);
    UNIT_TEST_CHECK(swapchain.acquireNextImage(fixture.context.device, VK_NULL_HANDLE, UINT64_MAX, fenceWaitSem, VK_NULL_HANDLE, &imgIdx) == VK_SUCCESS);

    VkSwapchainPresentFenceInfoEXT fenceNode{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT, nullptr, 1, &presentFence};
    extNode.pNext   = reinterpret_cast<const VkBaseInStructure*>(&fenceNode);  // Link Vulkan pNext test chain.
    fenceNode.pNext = &extNode;
    outRes          = VK_NOT_READY;
    presentInfo     = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, &extNode, 1, &fenceWaitSem, 1, &fakeSc, &imgIdx, &outRes};
    UNIT_TEST_CHECK(swapchain.queuePresent(queue, &presentInfo) == VK_SUCCESS && outRes == VK_SUCCESS);
    {
        std::lock_guard<std::mutex> lock(fixture.mutex);
        UNIT_TEST_CHECK(fixture.presentFenceCalls == 1 && fixture.lastPresentFence == presentFence);
    }
    FiVulkanWrapper().vkDestroySemaphore(fixture.context.device, fenceWaitSem, nullptr);
    vkDestroyFence(fixture.context.device, presentFence, nullptr);

    // Verify > MaxExternalWaitCount (29) binary semaphores after acquireNextImage are all drained and presented cleanly.
    constexpr size_t                                  kBatchTestSemaphoreCount = SubmissionSemaphores::MaxExternalWaitCount + 1;
    std::array<VkSemaphore, kBatchTestSemaphoreCount> batchSemaphores{};
    for (auto& sem : batchSemaphores)
        UNIT_TEST_CHECK(FiVulkanWrapper().vkCreateSemaphore(fixture.context.device, &semInfo, nullptr, &sem) == VK_SUCCESS);

    UNIT_TEST_CHECK(swapchain.acquireNextImage(fixture.context.device, VK_NULL_HANDLE, UINT64_MAX, batchSemaphores[0], VK_NULL_HANDLE, &imgIdx) == VK_SUCCESS);
    outRes      = VK_NOT_READY;
    presentInfo = {
        VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, static_cast<uint32_t>(batchSemaphores.size()), batchSemaphores.data(), 1, &fakeSc, &imgIdx, &outRes};
    UNIT_TEST_CHECK(swapchain.queuePresent(queue, &presentInfo) == VK_SUCCESS && outRes == VK_SUCCESS);
    {
        std::lock_guard<std::mutex> lock(fixture.mutex);
        for (VkSemaphore sem : batchSemaphores)
            UNIT_TEST_CHECK(fixture.consumedWaitSemaphores.count(sem) == 1);
    }
    for (VkSemaphore sem : batchSemaphores)
        FiVulkanWrapper().vkDestroySemaphore(fixture.context.device, sem, nullptr);

    UNIT_TEST_CHECK(fixture.SubmitOneFrame(swapchain));
    swapchain.destroySwapchain(fixture.context.device, nullptr);
    UNIT_TEST_CHECK(fixture.invalidHandleAccesses == 0);
    UNIT_TEST_CHECK(fixture.TotalLiveGpuObjects() == 0);
    return true;
}

UNIT_TEST_CASE(backend_vk, failed_swapchain_replacement_destroys_retired_swapchain)
{
    SwapchainTeardownFixture fixture;
    if (!fixture.Initialize())
        UNIT_TEST_FAIL("Swapchain teardown fixture: " + fixture.error);

    VkSwapchainCreateInfoKHR createInfo{};
    createInfo.sType            = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    createInfo.surface          = reinterpret_cast<VkSurfaceKHR>(&fixture.fakeSurfaceTag);
    createInfo.minImageCount    = 3;
    createInfo.imageFormat      = VK_FORMAT_R8G8B8A8_UNORM;
    createInfo.imageColorSpace  = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    createInfo.imageExtent      = {64, 64};
    createInfo.imageArrayLayers = 1;
    createInfo.imageUsage       = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    createInfo.preTransform     = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    createInfo.compositeAlpha   = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    createInfo.presentMode      = VK_PRESENT_MODE_FIFO_KHR;
    createInfo.clipped          = VK_TRUE;

    VkSwapchainKHR oldSwapchain = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(FiVulkanWrapper().vkCreateSwapchainKHR(fixture.context.device, &createInfo, nullptr, &oldSwapchain) == VK_SUCCESS);
    UNIT_TEST_CHECK(oldSwapchain != VK_NULL_HANDLE);
    UNIT_TEST_CHECK(fixture.TotalLiveGpuObjects() == 1);

    // Exceed maximum supported image count so init() fails before assigning presentInfo.device.
    createInfo.minImageCount = FFX_FRAME_INTERPOLATION_SWAP_CHAIN_MAX_BUFFER_COUNT + 1;

    VkFrameInterpolationInfoFFX fiInfo{};
    fiInfo.device            = fixture.context.device;
    fiInfo.physicalDevice    = fixture.context.physicalDevice;
    fiInfo.gameQueue         = {reinterpret_cast<VkQueue>(&fixture.fakeGameQueueTag), 0, nullptr};
    fiInfo.asyncComputeQueue = {reinterpret_cast<VkQueue>(&fixture.fakeGameQueueTag), 0, nullptr};
    fiInfo.presentQueue      = {reinterpret_cast<VkQueue>(&fixture.fakePresentQueueTag), 0, nullptr};
    fiInfo.imageAcquireQueue = {reinterpret_cast<VkQueue>(&fixture.fakePresentQueueTag), 0, nullptr};
    fiInfo.compositionMode   = VK_COMPOSITION_MODE_PRESENT_QUEUE_FFX;

    {
        std::lock_guard<std::mutex> lock(fixture.mutex);
        fixture.teardownStarted = true;
    }

    FfxSwapchain       gameSwapChain = ffxGetSwapchainVK(oldSwapchain);
    const FfxErrorCode replaceResult =
        ffxReplaceSwapchainForFrameinterpolationVK(ffxGetCommandQueueVK(fiInfo.gameQueue.queue), gameSwapChain, &createInfo, &fiInfo);

    UNIT_TEST_CHECK(replaceResult == FFX_ERROR_BACKEND_API_ERROR);
    UNIT_TEST_CHECK(gameSwapChain == nullptr);
    UNIT_TEST_CHECK(fixture.destroysBeforeFinalDeviceIdle == 0);
    UNIT_TEST_CHECK(fixture.invalidHandleAccesses == 0);
    UNIT_TEST_CHECK(fixture.TotalLiveGpuObjects() == 0);
    return true;
}

UNIT_TEST_CASE(backend_vk, ui_double_buffer_copy_waits_host_side)
{
    SwapchainTeardownFixture fixture;
    if (!fixture.Initialize())
        UNIT_TEST_FAIL("Swapchain teardown fixture: " + fixture.error);

    {
        FrameInterpolationSwapChainVK swapchain;
        UNIT_TEST_CHECK(fixture.InitSwapchainAndEnableFg(swapchain));

        VkImageCreateInfo uiImgInfo{};
        uiImgInfo.sType       = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        uiImgInfo.imageType   = VK_IMAGE_TYPE_2D;
        uiImgInfo.format      = VK_FORMAT_R8G8B8A8_UNORM;
        uiImgInfo.extent      = {64, 64, 1};
        uiImgInfo.mipLevels   = 1;
        uiImgInfo.arrayLayers = 1;
        uiImgInfo.samples     = VK_SAMPLE_COUNT_1_BIT;
        VkImage uiImage       = VK_NULL_HANDLE;
        UNIT_TEST_CHECK(FiVulkanWrapper().vkCreateImage(fixture.context.device, &uiImgInfo, nullptr, &uiImage) == VK_SUCCESS);

        FfxResourceDescription uiDesc{};
        uiDesc.type             = FFX_RESOURCE_TYPE_TEXTURE2D;
        uiDesc.format           = FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
        uiDesc.width            = 64;
        uiDesc.height           = 64;
        uiDesc.depth            = 1;
        uiDesc.mipCount         = 1;
        const FfxResource uiRes = ffxGetResourceVK(uiImage, uiDesc, nullptr, FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        swapchain.registerUiResource(uiRes, FFX_UI_COMPOSITION_FLAG_ENABLE_INTERNAL_UI_DOUBLE_BUFFERING);

        // Frame 1: creates uiReplacementBuffer and completes composition on presentQueue.
        UNIT_TEST_CHECK(fixture.compositionSemaphore != VK_NULL_HANDLE);
        UNIT_TEST_CHECK(fixture.SubmitOneFrame(swapchain));
        {
            std::unique_lock<std::mutex> lock(fixture.mutex);
            UNIT_TEST_CHECK(fixture.cv.wait_for(lock, std::chrono::seconds(2), [&] {
                auto it = fixture.liveSemaphores.find(fixture.compositionSemaphore);
                return it != fixture.liveSemaphores.end() && it->second.currentValue >= 1 && fixture.uiCopyCmdCount >= 1;
            }));
        }

        // Frame 2: simulate in-flight composition on presentQueue (Frame 1 reader value = 1).
        // Game queue must NOT carry a GPU wait on presentQueue's timeline semaphore (Issue 05 deadlock).
        swapchain.registerUiResource(uiRes, FFX_UI_COMPOSITION_FLAG_ENABLE_INTERNAL_UI_DOUBLE_BUFFERING);
        constexpr uint64_t kFrame1UiReaderValue = 1;
        {
            std::lock_guard<std::mutex> lock(fixture.mutex);
            auto                        it = fixture.liveSemaphores.find(fixture.compositionSemaphore);
            UNIT_TEST_CHECK(it != fixture.liveSemaphores.end() && it->second.currentValue >= kFrame1UiReaderValue);
            it->second.currentValue = kFrame1UiReaderValue - 1;
        }
        bool        observedExactCompositionWait = false;
        std::thread releaseComposition([&] {
            std::unique_lock<std::mutex> lock(fixture.mutex);
            observedExactCompositionWait = fixture.cv.wait_for(lock, std::chrono::seconds(2), [&] {
                return fixture.lastHostWaitPresentSemaphore == fixture.compositionSemaphore && fixture.lastHostWaitPresentValue == kFrame1UiReaderValue;
            });
            if (observedExactCompositionWait)
            {
                auto it = fixture.liveSemaphores.find(fixture.compositionSemaphore);
                if (it != fixture.liveSemaphores.end())
                    it->second.currentValue = it->second.targetValue;
                fixture.cv.notify_all();
            }
        });

        const bool frame2Submitted = fixture.SubmitOneFrame(swapchain);
        releaseComposition.join();

        UNIT_TEST_CHECK(frame2Submitted);
        UNIT_TEST_CHECK(observedExactCompositionWait);
        UNIT_TEST_CHECK(fixture.uiCopySubmitWaitsOnPresentTimeline == 0);
        UNIT_TEST_CHECK(fixture.hostWaitsOnPresentQueueTimeline >= 1);
        UNIT_TEST_CHECK(fixture.uiCopyCmdCount == 2);

        // Wait for Frame 2 (A) to finish all presenter submissions (Frame 1 reset = 1 present,
        // Frame 2 = 2 presents => 3 total) and ensure every presenter timeline (composition,
        // present, and replacementBuffer) has reached 3 before staging Frame 3 (B).
        std::unordered_map<VkSemaphore, uint64_t> frame2Targets;
        {
            std::unique_lock<std::mutex> lock(fixture.mutex);
            UNIT_TEST_CHECK(fixture.cv.wait_for(lock, std::chrono::seconds(2), [&] {
                if (fixture.presentCallbackWithUiCount < 3 || fixture.presentQueueSignaledTimelines.size() < 3)
                    return false;
                for (VkSemaphore sem : fixture.presentQueueSignaledTimelines)
                {
                    auto it = fixture.liveSemaphores.find(sem);
                    if (it == fixture.liveSemaphores.end() || it->second.currentValue < 3)
                        return false;
                }
                return true;
            }));
            fixture.holdPresentQueueTimelineSignal = true;
            for (VkSemaphore sem : fixture.presentQueueSignaledTimelines)
            {
                auto it = fixture.liveSemaphores.find(sem);
                if (it != fixture.liveSemaphores.end() && it->second.currentValue > 0)
                {
                    frame2Targets[sem] = it->second.targetValue;
                    it->second.currentValue -= 1;
                }
            }
        }

        // Frame 3 (B): simulate stalled composition from Frame 2 (A); host wait must time out
        // without overwriting uiReplacementBuffer or advancing its last-reader value.
        swapchain.registerUiResource(uiRes, FFX_UI_COMPOSITION_FLAG_ENABLE_INTERNAL_UI_DOUBLE_BUFFERING);
        UNIT_TEST_CHECK(fixture.SubmitOneFrame(swapchain));
        UNIT_TEST_CHECK(fixture.uiCopySubmitWaitsOnPresentTimeline == 0);
        UNIT_TEST_CHECK(fixture.uiCopyCmdCount == 2);

        // Wait for Frame 3's composition callback to run and confirm it received an empty UI surface.
        {
            std::unique_lock<std::mutex> lock(fixture.mutex);
            UNIT_TEST_CHECK(fixture.cv.wait_for(lock, std::chrono::seconds(2), [&] { return fixture.presentCallbackWithEmptyUiCount >= 1; }));

            // Frame 4 (C) recovery: complete Frame 2 (A) while keeping Frame 3 (B) pending.
            // Because Frame 3 did not read uiReplacementBuffer, its reuse target must stay at
            // Frame 2's value so Frame 4 copies immediately without stalling on Frame 3.
            for (const auto& [sem, target] : frame2Targets)
            {
                auto it = fixture.liveSemaphores.find(sem);
                if (it != fixture.liveSemaphores.end())
                    it->second.currentValue = target;
            }
            fixture.cv.notify_all();
        }

        swapchain.registerUiResource(uiRes, FFX_UI_COMPOSITION_FLAG_ENABLE_INTERNAL_UI_DOUBLE_BUFFERING);
        UNIT_TEST_CHECK(fixture.SubmitOneFrame(swapchain));
        UNIT_TEST_CHECK(fixture.uiCopySubmitWaitsOnPresentTimeline == 0);
        UNIT_TEST_CHECK(fixture.uiCopyCmdCount == 3);

        {
            std::lock_guard<std::mutex> lock(fixture.mutex);
            fixture.holdPresentQueueTimelineSignal = false;
            fixture.teardownStarted                = true;
        }
        swapchain.destroySwapchain(fixture.context.device, nullptr);
        FiVulkanWrapper().vkDestroyImage(fixture.context.device, uiImage, nullptr);
    }

    UNIT_TEST_CHECK(fixture.invalidHandleAccesses == 0);
    UNIT_TEST_CHECK(fixture.TotalLiveGpuObjects() == 0);
    return true;
}

UNIT_TEST_CASE(backend_vk, ui_double_buffer_first_copy_skips_unrelated_wait)
{
    SwapchainTeardownFixture fixture;
    if (!fixture.Initialize())
        UNIT_TEST_FAIL("Swapchain teardown fixture: " + fixture.error);

    {
        FrameInterpolationSwapChainVK swapchain;
        UNIT_TEST_CHECK(fixture.InitSwapchainAndEnableFg(swapchain));

        VkImageCreateInfo uiImgInfo{};
        uiImgInfo.sType       = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        uiImgInfo.imageType   = VK_IMAGE_TYPE_2D;
        uiImgInfo.format      = VK_FORMAT_R8G8B8A8_UNORM;
        uiImgInfo.extent      = {64, 64, 1};
        uiImgInfo.mipLevels   = 1;
        uiImgInfo.arrayLayers = 1;
        uiImgInfo.samples     = VK_SAMPLE_COUNT_1_BIT;
        VkImage uiImage       = VK_NULL_HANDLE;
        UNIT_TEST_CHECK(FiVulkanWrapper().vkCreateImage(fixture.context.device, &uiImgInfo, nullptr, &uiImage) == VK_SUCCESS);

        FfxResourceDescription uiDesc{};
        uiDesc.type             = FFX_RESOURCE_TYPE_TEXTURE2D;
        uiDesc.format           = FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
        uiDesc.width            = 64;
        uiDesc.height           = 64;
        uiDesc.depth            = 1;
        uiDesc.mipCount         = 1;
        const FfxResource uiRes = ffxGetResourceVK(uiImage, uiDesc, nullptr, FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ);

        // Frame A: interpolated without internal UI double buffering, with composition held pending.
        {
            std::lock_guard<std::mutex> lock(fixture.mutex);
            fixture.holdPresentQueueTimelineSignal = true;
        }
        UNIT_TEST_CHECK(fixture.SubmitOneFrame(swapchain));
        {
            std::unique_lock<std::mutex> lock(fixture.mutex);
            UNIT_TEST_CHECK(fixture.cv.wait_for(lock, std::chrono::seconds(2), [&] { return !fixture.presentQueueSignaledTimelines.empty(); }));
        }

        // Frame B: enable internal UI double buffering while Frame A's composition is still pending.
        // The freshly allocated snapshot has no prior reader, so the first copy must proceed without
        // a host wait and without stalling on Frame A.
        swapchain.registerUiResource(uiRes, FFX_UI_COMPOSITION_FLAG_ENABLE_INTERNAL_UI_DOUBLE_BUFFERING);
        UNIT_TEST_CHECK(fixture.SubmitOneFrame(swapchain));

        UNIT_TEST_CHECK(fixture.uiCopySubmitWaitsOnPresentTimeline == 0);
        UNIT_TEST_CHECK(fixture.hostWaitsOnPresentQueueTimeline == 0);
        UNIT_TEST_CHECK(fixture.uiCopyCmdCount == 1);

        {
            std::lock_guard<std::mutex> lock(fixture.mutex);
            fixture.holdPresentQueueTimelineSignal = false;
            fixture.teardownStarted                = true;
        }
        swapchain.destroySwapchain(fixture.context.device, nullptr);
        FiVulkanWrapper().vkDestroyImage(fixture.context.device, uiImage, nullptr);
    }

    UNIT_TEST_CHECK(fixture.invalidHandleAccesses == 0);
    UNIT_TEST_CHECK(fixture.TotalLiveGpuObjects() == 0);
    return true;
}

UNIT_TEST_CASE(backend_vk, swapchain_destructor_joins_threads_and_pairs_allocator)
{
    // 1. Direct destruction without init() must not touch uninitialized sync primitives.
    {
        FrameInterpolationSwapChainVK uninitializedSwapchain;
    }

    SwapchainTeardownFixture fixture;
    if (!fixture.Initialize())
        UNIT_TEST_FAIL("Swapchain teardown fixture: " + fixture.error);

    VkSwapchainCreateInfoKHR createInfo{};
    createInfo.sType            = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    createInfo.surface          = reinterpret_cast<VkSurfaceKHR>(&fixture.fakeSurfaceTag);
    createInfo.minImageCount    = 3;
    createInfo.imageFormat      = VK_FORMAT_R8G8B8A8_UNORM;
    createInfo.imageColorSpace  = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    createInfo.imageExtent      = {64, 64};
    createInfo.imageArrayLayers = 1;
    createInfo.imageUsage       = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    createInfo.preTransform     = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    createInfo.compositeAlpha   = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    createInfo.presentMode      = VK_PRESENT_MODE_FIFO_KHR;
    createInfo.clipped          = VK_TRUE;

    VkFrameInterpolationInfoFFX fiInfo{};
    fiInfo.device            = fixture.context.device;
    fiInfo.physicalDevice    = fixture.context.physicalDevice;
    fiInfo.gameQueue         = {reinterpret_cast<VkQueue>(&fixture.fakeGameQueueTag), 0, nullptr};
    fiInfo.asyncComputeQueue = {reinterpret_cast<VkQueue>(&fixture.fakeGameQueueTag), 0, nullptr};
    fiInfo.presentQueue      = {reinterpret_cast<VkQueue>(&fixture.fakePresentQueueTag), 0, nullptr};
    fiInfo.imageAcquireQueue = {reinterpret_cast<VkQueue>(&fixture.fakePresentQueueTag), 0, nullptr};
    fiInfo.compositionMode   = VK_COMPOSITION_MODE_PRESENT_QUEUE_FFX;

    // 2. vkCreateSwapchainFFX + vkDestroySwapchainFFX must pair custom VkAllocationCallbacks
    //    symmetrically (rather than raw delete) and keep ~FrameInterpolationSwapChainVK() idempotent.
    struct CustomAllocatorState
    {
        alignas(FrameInterpolationSwapChainVK) std::array<uint8_t, sizeof(FrameInterpolationSwapChainVK)> objectStorage{};
        uint32_t objectAllocations = 0;
        uint32_t objectFrees       = 0;
        bool     freedMatchingPtr  = false;
    } allocState;

    VkAllocationCallbacks customAllocator{};
    customAllocator.pUserData     = &allocState;
    customAllocator.pfnAllocation = [](void* pUserData, size_t size, size_t alignment, VkSystemAllocationScope) -> void* {
        auto* state = static_cast<CustomAllocatorState*>(pUserData);
        if (size == sizeof(FrameInterpolationSwapChainVK) && alignment == alignof(FrameInterpolationSwapChainVK) && state->objectAllocations == 0)
        {
            ++state->objectAllocations;
            return state->objectStorage.data();
        }
        return std::malloc(size);
    };
    customAllocator.pfnFree = [](void* pUserData, void* pMemory) {
        if (pMemory == nullptr)
            return;
        auto* state = static_cast<CustomAllocatorState*>(pUserData);
        if (pMemory == state->objectStorage.data())
        {
            ++state->objectFrees;
            state->freedMatchingPtr = true;
            return;
        }
        std::free(pMemory);
    };

    FfxSwapchainReplacementFunctions replacementFunctions{};
    UNIT_TEST_CHECK(ffxGetSwapchainReplacementFunctionsVK(reinterpret_cast<FfxDevice>(fixture.context.device), &replacementFunctions) == FFX_OK);
    UNIT_TEST_CHECK(replacementFunctions.createSwapchainFFX != nullptr);
    UNIT_TEST_CHECK(replacementFunctions.destroySwapchainKHR != nullptr);

    VkSwapchainKHR customAllocatedSwapchain = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(replacementFunctions.createSwapchainFFX(fixture.context.device, &createInfo, &customAllocator, &customAllocatedSwapchain, &fiInfo) ==
                    VK_SUCCESS);
    UNIT_TEST_CHECK(customAllocatedSwapchain == reinterpret_cast<VkSwapchainKHR>(allocState.objectStorage.data()));
    UNIT_TEST_CHECK(allocState.objectAllocations == 1);

    FfxFrameGenerationConfig fgConfig{};
    fgConfig.swapChain               = reinterpret_cast<FfxSwapchain>(customAllocatedSwapchain);
    fgConfig.frameGenerationEnabled  = true;
    fgConfig.presentCallback         = [](const FfxPresentCallbackDescription*, void*) -> FfxErrorCode { return FFX_OK; };
    fgConfig.frameGenerationCallback = [](const FfxFrameGenerationDispatchDescription*, void*) -> FfxErrorCode { return FFX_OK; };
    UNIT_TEST_CHECK(ffxSetFrameGenerationConfigToSwapchainVK(&fgConfig) == FFX_OK);

    UNIT_TEST_CHECK(fixture.SubmitOneFrame(*reinterpret_cast<FrameInterpolationSwapChainVK*>(customAllocatedSwapchain)));
    {
        std::unique_lock<std::mutex> lock(fixture.mutex);
        UNIT_TEST_CHECK(fixture.cv.wait_for(lock, std::chrono::seconds(2), [&] { return fixture.presentCalls >= 1; }));
        fixture.teardownStarted = true;
    }

    // Pass nullptr to destroySwapchainKHR to verify stored allocation callbacks are honored.
    replacementFunctions.destroySwapchainKHR(fixture.context.device, customAllocatedSwapchain, nullptr);

    UNIT_TEST_CHECK(allocState.objectFrees == 1);
    UNIT_TEST_CHECK(allocState.freedMatchingPtr);
    UNIT_TEST_CHECK(fixture.destroysBeforeFinalDeviceIdle == 0);
    UNIT_TEST_CHECK(fixture.invalidHandleAccesses == 0);
    UNIT_TEST_CHECK(fixture.TotalLiveGpuObjects() == 0);

    // 3. Direct ~FrameInterpolationSwapChainVK() without destroySwapchain() must stop and join
    //    both the interpolation and presenter threads before member destruction.
    {
        std::lock_guard<std::mutex> lock(fixture.mutex);
        fixture.teardownStarted          = false;
        fixture.finalDeviceIdleCompleted = false;
        fixture.presentCalls             = 0;
    }
    uint32_t presentsBeforeDirectDestruction = 0;
    {
        FrameInterpolationSwapChainVK directSwapchain;
        UNIT_TEST_CHECK(fixture.InitSwapchainAndEnableFg(directSwapchain));
        UNIT_TEST_CHECK(fixture.SubmitOneFrame(directSwapchain));

        std::unique_lock<std::mutex> lock(fixture.mutex);
        UNIT_TEST_CHECK(fixture.cv.wait_for(lock, std::chrono::seconds(2), [&] { return fixture.presentCalls >= 1; }));
        presentsBeforeDirectDestruction = fixture.presentCalls;
    }

    {
        std::lock_guard<std::mutex> lock(fixture.mutex);
        UNIT_TEST_CHECK(fixture.presentCalls == presentsBeforeDirectDestruction);
        UNIT_TEST_CHECK(fixture.invalidHandleAccesses == 0);
    }

    return true;
}

UNIT_TEST_CASE(backend_vk, present_queue_composition_preserves_backbuffer_ownership_on_missing_output)
{
    constexpr uint32_t gameFamily        = 0u;
    constexpr uint32_t presentFamily     = 1u;
    constexpr uint32_t asyncInterpFamily = 2u;
    constexpr uint32_t queueFamilyCount  = 3u;

    struct Subcase
    {
        bool separateInterpFamily;
        bool callbackSucceeds;
    };
    constexpr Subcase subcases[] = {
        {false, true},
        {false, false},
        {true, false},
    };

    for (const Subcase& subcase : subcases)
    {
        SwapchainTeardownFixture fixture;
        fixture.configuredQueueFamilyCount = queueFamilyCount;
        if (!fixture.Initialize())
            UNIT_TEST_FAIL("Swapchain teardown fixture: " + fixture.error);

        // Distinct non-null tags identify mock Vulkan handles in SwapchainTeardownFixture.
        const VkQueue      gameQueue            = reinterpret_cast<VkQueue>(&fixture.fakeGameQueueTag);
        const VkQueue      interpQueue          = reinterpret_cast<VkQueue>(&fixture.fakeInterpQueueTag);
        const VkQueue      presentQueue         = reinterpret_cast<VkQueue>(&fixture.fakePresentQueueTag);
        const VkSurfaceKHR fakeSurface          = reinterpret_cast<VkSurfaceKHR>(&fixture.fakeSurfaceTag);
        const uint32_t     expectedInterpFamily = subcase.separateInterpFamily ? asyncInterpFamily : gameFamily;
        const VkQueue      expectedInterpQueue  = subcase.separateInterpFamily ? interpQueue : gameQueue;

        VkSwapchainCreateInfoKHR createInfo{};
        createInfo.sType            = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        createInfo.surface          = fakeSurface;
        createInfo.minImageCount    = 3;
        createInfo.imageFormat      = VK_FORMAT_R8G8B8A8_UNORM;
        createInfo.imageColorSpace  = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        createInfo.imageExtent      = {64, 64};
        createInfo.imageArrayLayers = 1;
        createInfo.imageUsage       = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        createInfo.preTransform     = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        createInfo.compositeAlpha   = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        createInfo.presentMode      = VK_PRESENT_MODE_FIFO_KHR;
        createInfo.clipped          = VK_TRUE;

        VkFrameInterpolationInfoFFX fiInfo{};
        fiInfo.device            = fixture.context.device;
        fiInfo.physicalDevice    = fixture.context.physicalDevice;
        fiInfo.gameQueue         = {gameQueue, gameFamily, nullptr};
        fiInfo.asyncComputeQueue = {expectedInterpQueue, expectedInterpFamily, nullptr};
        fiInfo.presentQueue      = {presentQueue, presentFamily, nullptr};
        fiInfo.imageAcquireQueue = {presentQueue, presentFamily, nullptr};
        fiInfo.compositionMode   = VK_COMPOSITION_MODE_PRESENT_QUEUE_FFX;

        FrameInterpolationSwapChainVK swapchain;
        UNIT_TEST_CHECK(swapchain.init(&createInfo, &fiInfo) == VK_SUCCESS);

        struct CallbackCapture
        {
            bool    succeedNext           = true;
            VkImage lastBackbufferImage   = VK_NULL_HANDLE;
            VkImage lastInterpolatedImage = VK_NULL_HANDLE;
        } capture{};

        FfxFrameGenerationConfig config{};
        // FfxSwapchain is an opaque pointer handle to FrameInterpolationSwapChainVK.
        config.swapChain                      = reinterpret_cast<FfxSwapchain>(&swapchain);
        config.frameGenerationEnabled         = true;
        config.allowAsyncWorkloads            = subcase.separateInterpFamily;
        config.presentCallback                = [](const FfxPresentCallbackDescription*, void*) -> FfxErrorCode { return FFX_OK; };
        config.frameGenerationCallbackContext = &capture;
        config.frameGenerationCallback        = [](const FfxFrameGenerationDispatchDescription* desc, void* userCtx) -> FfxErrorCode {
            auto* state = static_cast<CallbackCapture*>(userCtx);
            if (state && desc)
            {
                state->lastBackbufferImage   = static_cast<VkImage>(desc->presentColor.resource);
                state->lastInterpolatedImage = static_cast<VkImage>(desc->outputs[0].resource);
                return state->succeedNext ? FFX_OK : FFX_ERROR_INVALID_ARGUMENT;
            }
            return FFX_ERROR_INVALID_ARGUMENT;
        };
        swapchain.setFrameGenerationConfig(&config);

        // Frame 1 clears frameInterpolationResetCondition.
        capture.succeedNext = true;
        UNIT_TEST_CHECK(fixture.SubmitOneFrame(swapchain));
        {
            std::unique_lock<std::mutex> lock(fixture.mutex);
            UNIT_TEST_CHECK(fixture.cv.wait_for(lock, std::chrono::seconds(2), [&] { return fixture.presentCalls >= 1; }));
            fixture.submittedImageBarriers.clear();
        }

        // Frame 2 exercises steady-state interpolation or missing-generated-output fallback.
        capture.succeedNext                 = subcase.callbackSucceeds;
        const uint32_t expectedPresentCalls = subcase.callbackSucceeds ? 3u : 2u;
        UNIT_TEST_CHECK(fixture.SubmitOneFrame(swapchain));

        std::vector<SwapchainTeardownFixture::SubmittedImageBarrier> barriersSnapshot;
        {
            std::unique_lock<std::mutex> lock(fixture.mutex);
            UNIT_TEST_CHECK(fixture.cv.wait_for(lock, std::chrono::seconds(2), [&] { return fixture.presentCalls >= expectedPresentCalls; }));
            barriersSnapshot = fixture.submittedImageBarriers;
        }

        UNIT_TEST_CHECK(capture.lastBackbufferImage != VK_NULL_HANDLE);
        UNIT_TEST_CHECK(capture.lastInterpolatedImage != VK_NULL_HANDLE);

        const auto countMatchingBarriers = [&](VkQueue queue, VkImage image, uint32_t srcFamily, uint32_t dstFamily) {
            uint32_t matches = 0;
            for (const auto& entry : barriersSnapshot)
            {
                if (entry.queue == queue && entry.barrier.image == image && entry.barrier.srcQueueFamilyIndex == srcFamily &&
                    entry.barrier.dstQueueFamilyIndex == dstFamily)
                {
                    ++matches;
                }
            }
            return matches;
        };

        // Backbuffer release on interpolationQueue must pair 1:1 with acquire on presentQueue even when callback fails.
        UNIT_TEST_CHECK(countMatchingBarriers(expectedInterpQueue, capture.lastBackbufferImage, expectedInterpFamily, presentFamily) == 1u);
        UNIT_TEST_CHECK(countMatchingBarriers(presentQueue, capture.lastBackbufferImage, expectedInterpFamily, presentFamily) == 1u);

        if (subcase.separateInterpFamily)
        {
            // Game->interpolation ownership transfer must also remain paired when interpolation uses an async compute family.
            UNIT_TEST_CHECK(countMatchingBarriers(gameQueue, capture.lastBackbufferImage, gameFamily, asyncInterpFamily) == 1u);
            UNIT_TEST_CHECK(countMatchingBarriers(expectedInterpQueue, capture.lastBackbufferImage, gameFamily, asyncInterpFamily) == 1u);
        }

        if (subcase.callbackSucceeds)
        {
            UNIT_TEST_CHECK(countMatchingBarriers(expectedInterpQueue, capture.lastInterpolatedImage, expectedInterpFamily, presentFamily) == 1u);
            UNIT_TEST_CHECK(countMatchingBarriers(presentQueue, capture.lastInterpolatedImage, expectedInterpFamily, presentFamily) == 1u);
        }
        else
        {
            uint32_t interpolatedImageBarrierCount = 0;
            for (const auto& entry : barriersSnapshot)
            {
                if (entry.barrier.image == capture.lastInterpolatedImage)
                    ++interpolatedImageBarrierCount;
            }
            UNIT_TEST_CHECK(interpolatedImageBarrierCount == 0u);
        }

        swapchain.destroySwapchain(fixture.context.device, nullptr);
        UNIT_TEST_CHECK(fixture.invalidHandleAccesses == 0);
    }

    return true;
}

UNIT_TEST_CASE(backend_vk, vk_wrapper_initialization)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    const VkDeviceContext deviceContext = MakeDeviceContext(vkContext);
    if (!InitVulkanWrapper(deviceContext))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("Vulkan wrapper initialization unsupported on this Vulkan runtime.");
    }

    const VkFunctionTable& table = VulkanWrapper();
    UNIT_TEST_CHECK(table.initialized);
    UNIT_TEST_CHECK(table.vkCreateImage != nullptr);
    UNIT_TEST_CHECK(table.vkCmdDispatch != nullptr);
    UNIT_TEST_CHECK(table.vkQueueSubmit != nullptr);

    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

UNIT_TEST_CASE(backend_vk, create_and_destroy_backend_context)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    if (!InitVulkanWrapper(MakeDeviceContext(vkContext)))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("Vulkan wrapper initialization unsupported on this Vulkan runtime.");
    }

    FfxInterface         backendInterface{};
    std::vector<uint8_t> scratch;
    UNIT_TEST_CHECK(CreateBackendInterface(vkContext, backendInterface, scratch));
    UNIT_TEST_CHECK(backendInterface.fpCreateBackendContext != nullptr);
    UNIT_TEST_CHECK(backendInterface.fpDestroyBackendContext != nullptr);

    uint32_t effectContextId = 0;
    UNIT_TEST_CHECK(backendInterface.fpCreateBackendContext(&backendInterface, FFX_EFFECT_SHAREDAPIBACKEND, nullptr, &effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(backendInterface.fpDestroyBackendContext(&backendInterface, effectContextId) == FFX_OK);

    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

UNIT_TEST_CASE(backend_vk, find_memory_type_index_requires_all_requested_properties)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    if (!InitVulkanWrapper(MakeDeviceContext(vkContext)))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("Vulkan wrapper initialization unsupported on this Vulkan runtime.");
    }

    struct ScopedOverrideReset
    {
        ~ScopedOverrideReset()
        {
            gMemorySelectionOverride.active = false;
        }
    } resetGuard{};

    constexpr VkMemoryPropertyFlags kDeviceLocal  = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    constexpr VkMemoryPropertyFlags kHostVisible  = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    constexpr VkMemoryPropertyFlags kHostCoherent = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    constexpr VkMemoryPropertyFlags kHostCached   = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;

    constexpr std::array<VkMemoryPropertyFlags, 5> kMemoryTypes = {
        kHostVisible | kHostCached,
        kDeviceLocal,
        kHostVisible | kHostCoherent,
        kHostVisible | kHostCoherent | kHostCached,
        kDeviceLocal | kHostVisible | kHostCoherent,
    };

    gMemorySelectionOverride.realMemoryProperties             = vkContext.memoryProperties;
    gMemorySelectionOverride.memoryProperties                 = {};
    gMemorySelectionOverride.memoryProperties.memoryTypeCount = static_cast<uint32_t>(kMemoryTypes.size());
    for (uint32_t index = 0; index < kMemoryTypes.size(); ++index)
    {
        gMemorySelectionOverride.memoryProperties.memoryTypes[index].propertyFlags = kMemoryTypes[index];
    }
    gMemorySelectionOverride.memoryTypeBits               = (1u << kMemoryTypes.size()) - 1u;
    gMemorySelectionOverride.lastAllocatedMemoryTypeIndex = UINT32_MAX;
    gMemorySelectionOverride.active                       = true;

    FfxInterface         backendInterface{};
    std::vector<uint8_t> scratch;
    UNIT_TEST_CHECK(CreateBackendInterface(vkContext, backendInterface, scratch));

    uint32_t           effectContextId = 0;
    const FfxErrorCode createResult    = backendInterface.fpCreateBackendContext(&backendInterface, FFX_EFFECT_SHAREDAPIBACKEND, nullptr, &effectContextId);
    gMemorySelectionOverride.active    = false;

    if (createResult == FFX_OK)
    {
        UNIT_TEST_CHECK(backendInterface.fpDestroyBackendContext(&backendInterface, effectContextId) == FFX_OK);
    }
    UNIT_TEST_CHECK(createResult == FFX_OK);
    UNIT_TEST_CHECK(gMemorySelectionOverride.lastAllocatedMemoryTypeIndex == 4);

    // When the only D|V|C candidate (bit 4) is unavailable, D|V must return UINT32_MAX and fall back to V|C (index 2).
    gMemorySelectionOverride.memoryTypeBits               = 0x0Fu;
    gMemorySelectionOverride.lastAllocatedMemoryTypeIndex = UINT32_MAX;
    gMemorySelectionOverride.active                       = true;

    const FfxErrorCode fallbackResult = backendInterface.fpCreateBackendContext(&backendInterface, FFX_EFFECT_SHAREDAPIBACKEND, nullptr, &effectContextId);
    gMemorySelectionOverride.active   = false;

    if (fallbackResult == FFX_OK)
    {
        UNIT_TEST_CHECK(backendInterface.fpDestroyBackendContext(&backendInterface, effectContextId) == FFX_OK);
    }
    unit_test::vk::DestroyVulkanContext(vkContext);

    UNIT_TEST_CHECK(fallbackResult == FFX_OK);
    UNIT_TEST_CHECK(gMemorySelectionOverride.lastAllocatedMemoryTypeIndex == 2);
    return true;
}

UNIT_TEST_CASE(backend_vk, create_register_and_destroy_resources)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    if (!InitVulkanWrapper(MakeDeviceContext(vkContext)))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("Vulkan wrapper initialization unsupported on this Vulkan runtime.");
    }

    FfxInterface         backendInterface{};
    std::vector<uint8_t> scratch;
    UNIT_TEST_CHECK(CreateBackendInterface(vkContext, backendInterface, scratch));

    uint32_t effectContextId = 0;
    UNIT_TEST_CHECK(backendInterface.fpCreateBackendContext(&backendInterface, FFX_EFFECT_SHAREDAPIBACKEND, nullptr, &effectContextId) == FFX_OK);

    FfxCreateResourceDescription createDescription{};
    createDescription.heapType                     = FFX_HEAP_TYPE_DEFAULT;
    createDescription.resourceDescription.type     = FFX_RESOURCE_TYPE_TEXTURE2D;
    createDescription.resourceDescription.format   = FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
    createDescription.resourceDescription.width    = 64;
    createDescription.resourceDescription.height   = 64;
    createDescription.resourceDescription.depth    = 1;
    createDescription.resourceDescription.mipCount = 1;
    createDescription.resourceDescription.flags    = FFX_RESOURCE_FLAGS_NONE;
    createDescription.resourceDescription.usage    = FFX_RESOURCE_USAGE_UAV;
    createDescription.initialState                 = FFX_RESOURCE_STATE_GENERIC_UAV;
    createDescription.name                         = "unit_test_internal_resource";
    createDescription.id                           = 1;
    createDescription.initData.type                = FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED;

    FfxResourceInternal internalResource{};
    UNIT_TEST_CHECK(backendInterface.fpCreateResource(&backendInterface, &createDescription, effectContextId, &internalResource) == FFX_OK);

    FfxGpuJobDescription barrierJob{};
    barrierJob.jobType                    = FFX_GPU_JOB_BARRIER;
    barrierJob.barrierDescriptor.resource = internalResource;
    barrierJob.barrierDescriptor.newState = FFX_RESOURCE_STATE_COPY_DEST;
    UNIT_TEST_CHECK(backendInterface.fpScheduleGpuJob(&backendInterface, &barrierJob) == FFX_OK);

    VkCommandBuffer abortCommandBuffer = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(unit_test::vk::BeginCommandBuffer(vkContext, abortCommandBuffer, &errorMessage));
    UNIT_TEST_CHECK(backendInterface.fpUnregisterResources(&backendInterface, ffxGetCommandListVK(abortCommandBuffer), effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(backendInterface.fpExecuteGpuJobs(&backendInterface, ffxGetCommandListVK(abortCommandBuffer), effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(unit_test::vk::SubmitCommandBuffer(vkContext, abortCommandBuffer, &errorMessage));
    UNIT_TEST_CHECK(backendInterface.fpGetResource(&backendInterface, internalResource).state == FFX_RESOURCE_STATE_GENERIC_UAV);

    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, internalResource, effectContextId) == FFX_OK);

    unit_test::vk::Image externalImage{};
    UNIT_TEST_CHECK(unit_test::vk::CreateImage2D(vkContext,
                                                 64,
                                                 64,
                                                 VK_FORMAT_R8G8B8A8_UNORM,
                                                 VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                                 externalImage,
                                                 &errorMessage));
    UNIT_TEST_CHECK(unit_test::vk::ClearImage(vkContext, externalImage, {0.0f, 0.0f, 0.0f, 1.0f}, &errorMessage));

    const FfxResource externalResource =
        unit_test::vk::MakeFfxImageResource(externalImage, FFX_RESOURCE_USAGE_UAV, FFX_RESOURCE_STATE_GENERIC_UAV, "unit_test_external_resource");

    FfxResourceInternal registeredResource{};
    UNIT_TEST_CHECK(backendInterface.fpRegisterResource(&backendInterface, &externalResource, effectContextId, &registeredResource) == FFX_OK);

    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(unit_test::vk::BeginCommandBuffer(vkContext, commandBuffer, &errorMessage));
    UNIT_TEST_CHECK(backendInterface.fpUnregisterResources(&backendInterface, ffxGetCommandListVK(commandBuffer), effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(unit_test::vk::SubmitCommandBuffer(vkContext, commandBuffer, &errorMessage));

    unit_test::vk::DestroyImage(vkContext, externalImage);
    UNIT_TEST_CHECK(backendInterface.fpDestroyBackendContext(&backendInterface, effectContextId) == FFX_OK);

    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

UNIT_TEST_CASE(backend_vk, unregister_resources_flush_barriers_at_capacity)
{
    constexpr uint32_t resourceCount = FFX_MAX_BARRIERS + 2;
    constexpr uint32_t bufferFill    = 0x12345678u;

    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    if (!InitVulkanWrapper(MakeDeviceContext(vkContext)))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("Vulkan wrapper initialization unsupported on this Vulkan runtime.");
    }

    FfxInterface         backendInterface{};
    std::vector<uint8_t> scratch;
    UNIT_TEST_CHECK(CreateBackendInterface(vkContext, backendInterface, scratch));

    uint32_t effectContextId = 0;
    UNIT_TEST_CHECK(backendInterface.fpCreateBackendContext(&backendInterface, FFX_EFFECT_SHAREDAPIBACKEND, nullptr, &effectContextId) == FFX_OK);

    std::array<unit_test::vk::Image, resourceCount>  images{};
    std::array<unit_test::vk::Buffer, resourceCount> buffers{};
    std::array<FfxResourceInternal, resourceCount>   imageResources{};
    std::array<FfxResourceInternal, resourceCount>   bufferResources{};
    const VkImageUsageFlags  imageUsage  = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const VkBufferUsageFlags bufferUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;

    VkBufferCreateInfo bufferCreateInfo{};
    bufferCreateInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferCreateInfo.size        = barrierTestBufferSize;
    bufferCreateInfo.usage       = bufferUsage;
    bufferCreateInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    for (uint32_t index = 0; index < resourceCount; ++index)
    {
        UNIT_TEST_CHECK(unit_test::vk::CreateImage2D(
            vkContext, barrierTestImageWidth, barrierTestImageHeight, VK_FORMAT_R8G8B8A8_UNORM, imageUsage, images[index], &errorMessage));
        UNIT_TEST_CHECK(
            unit_test::vk::CreateBuffer(vkContext, barrierTestBufferSize, bufferUsage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, buffers[index], &errorMessage));
    }

    std::array<VkImageMemoryBarrier2, resourceCount> initialImageBarriers{};
    for (uint32_t index = 0; index < resourceCount; ++index)
    {
        VkImageMemoryBarrier2& barrier          = initialImageBarriers[index];
        barrier.sType                           = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        barrier.srcStageMask                    = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        barrier.dstStageMask                    = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        barrier.dstAccessMask                   = VK_ACCESS_2_TRANSFER_READ_BIT;
        barrier.oldLayout                       = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout                       = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
        barrier.image                           = images[index].image;
        barrier.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel   = 0;
        barrier.subresourceRange.levelCount     = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount     = 1;
    }

    VkCommandBuffer initializationCommandBuffer = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(unit_test::vk::BeginCommandBuffer(vkContext, initializationCommandBuffer, &errorMessage));
    VkDependencyInfo initialImageDependencies{};
    initialImageDependencies.sType                   = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    initialImageDependencies.imageMemoryBarrierCount = resourceCount;
    initialImageDependencies.pImageMemoryBarriers    = initialImageBarriers.data();
    VulkanWrapper().vkCmdPipelineBarrier2(initializationCommandBuffer, &initialImageDependencies);
    UNIT_TEST_CHECK(unit_test::vk::SubmitCommandBuffer(vkContext, initializationCommandBuffer, &errorMessage));

    const VkDeviceSize    imageReadbackSize    = static_cast<VkDeviceSize>(resourceCount) * barrierTestImageByteSize;
    const VkDeviceSize    bufferReadbackOffset = imageReadbackSize;
    const VkDeviceSize    readbackSize         = imageReadbackSize + static_cast<VkDeviceSize>(resourceCount) * barrierTestBufferSize;
    unit_test::vk::Buffer readbackBuffer{};
    UNIT_TEST_CHECK(unit_test::vk::CreateBuffer(vkContext,
                                                readbackSize,
                                                VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                                readbackBuffer,
                                                &errorMessage));

    for (uint32_t index = 0; index < resourceCount; ++index)
    {
        const FfxResource externalImage =
            unit_test::vk::MakeFfxImageResource(images[index], FFX_RESOURCE_USAGE_UAV, FFX_RESOURCE_STATE_COPY_SRC, "unit_test_barrier_image");
        UNIT_TEST_CHECK(backendInterface.fpRegisterResource(&backendInterface, &externalImage, effectContextId, &imageResources[index]) == FFX_OK);
    }

    for (uint32_t index = 0; index < resourceCount; ++index)
    {
        const FfxResourceDescription bufferDescription = ffxGetBufferResourceDescriptionVK(buffers[index].buffer, bufferCreateInfo, FFX_RESOURCE_USAGE_UAV);
        const FfxResource            externalBuffer =
            ffxGetResourceVK(reinterpret_cast<void*>(buffers[index].buffer), bufferDescription, "unit_test_barrier_buffer", FFX_RESOURCE_STATE_COPY_SRC);
        UNIT_TEST_CHECK(backendInterface.fpRegisterResource(&backendInterface, &externalBuffer, effectContextId, &bufferResources[index]) == FFX_OK);
    }

    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(unit_test::vk::BeginCommandBuffer(vkContext, commandBuffer, &errorMessage));

    constexpr std::array<float, 4> clearColor{0.25f, 0.5f, 0.75f, 1.0f};
    for (uint32_t index = 0; index < resourceCount; ++index)
    {
        FfxGpuJobDescription clearImageJob{};
        clearImageJob.jobType                   = FFX_GPU_JOB_CLEAR_FLOAT;
        clearImageJob.clearJobDescriptor.target = imageResources[index];
        for (uint32_t channel = 0; channel < clearColor.size(); ++channel)
            clearImageJob.clearJobDescriptor.color[channel] = clearColor[channel];
        UNIT_TEST_CHECK(backendInterface.fpScheduleGpuJob(&backendInterface, &clearImageJob) == FFX_OK);

        FfxGpuJobDescription clearBufferJob{};
        clearBufferJob.jobType                         = FFX_GPU_JOB_CLEAR_UINT;
        clearBufferJob.clearUintJobDescriptor.target   = bufferResources[index];
        clearBufferJob.clearUintJobDescriptor.color[0] = bufferFill;
        UNIT_TEST_CHECK(backendInterface.fpScheduleGpuJob(&backendInterface, &clearBufferJob) == FFX_OK);
    }

    UNIT_TEST_CHECK(backendInterface.fpExecuteGpuJobs(&backendInterface, ffxGetCommandListVK(commandBuffer), effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(backendInterface.fpUnregisterResources(&backendInterface, ffxGetCommandListVK(commandBuffer), effectContextId) == FFX_OK);

    for (uint32_t index = 0; index < resourceCount; ++index)
    {
        VkBufferImageCopy imageCopy{};
        imageCopy.bufferOffset                = static_cast<VkDeviceSize>(index) * barrierTestImageByteSize;
        imageCopy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        imageCopy.imageSubresource.layerCount = 1;
        imageCopy.imageExtent                 = {barrierTestImageWidth, barrierTestImageHeight, 1};
        VulkanWrapper().vkCmdCopyImageToBuffer(commandBuffer, images[index].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readbackBuffer.buffer, 1, &imageCopy);

        VkBufferCopy bufferCopy{};
        bufferCopy.dstOffset = bufferReadbackOffset + static_cast<VkDeviceSize>(index) * barrierTestBufferSize;
        bufferCopy.size      = barrierTestBufferSize;
        VulkanWrapper().vkCmdCopyBuffer(commandBuffer, buffers[index].buffer, readbackBuffer.buffer, 1, &bufferCopy);
    }

    UNIT_TEST_CHECK(unit_test::vk::SubmitCommandBuffer(vkContext, commandBuffer, &errorMessage));

    void* mappedReadback = nullptr;
    UNIT_TEST_CHECK(VulkanWrapper().vkMapMemory(vkContext.device, readbackBuffer.memory, 0, readbackSize, 0, &mappedReadback) == VK_SUCCESS);
    const auto*                      readbackBytes = static_cast<const uint8_t*>(mappedReadback);
    constexpr std::array<uint8_t, 4> expectedColor{64, 128, 191, 255};
    for (uint32_t index = 0; index < resourceCount; ++index)
    {
        const VkDeviceSize imageOffset = static_cast<VkDeviceSize>(index) * barrierTestImageByteSize;
        for (uint32_t channel = 0; channel < expectedColor.size(); ++channel)
        {
            const int difference = static_cast<int>(readbackBytes[imageOffset + channel]) - expectedColor[channel];
            UNIT_TEST_CHECK(difference >= -1 && difference <= 1);
        }

        uint32_t           bufferValue  = 0;
        const VkDeviceSize bufferOffset = bufferReadbackOffset + static_cast<VkDeviceSize>(index) * barrierTestBufferSize;
        std::memcpy(&bufferValue, readbackBytes + bufferOffset, sizeof(bufferValue));
        UNIT_TEST_CHECK(bufferValue == bufferFill);
    }
    VulkanWrapper().vkUnmapMemory(vkContext.device, readbackBuffer.memory);

    UNIT_TEST_CHECK(backendInterface.fpDestroyBackendContext(&backendInterface, effectContextId) == FFX_OK);

    for (uint32_t index = 0; index < resourceCount; ++index)
    {
        unit_test::vk::DestroyImage(vkContext, images[index]);
        unit_test::vk::DestroyBuffer(vkContext, buffers[index]);
    }

    unit_test::vk::DestroyBuffer(vkContext, readbackBuffer);
    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

// Unregistration visits dynamically registered resources; backend-created aliases use the GPU-job API.
UNIT_TEST_CASE(backend_vk, api_gpu_job_clears_buffer_aliased_image)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    if (!InitVulkanWrapper(MakeDeviceContext(vkContext)))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("Vulkan wrapper initialization unsupported on this Vulkan runtime.");
    }

    FfxInterface         backendInterface{};
    std::vector<uint8_t> scratch;
    UNIT_TEST_CHECK(CreateBackendInterface(vkContext, backendInterface, scratch));

    uint32_t effectContextId = 0;
    UNIT_TEST_CHECK(backendInterface.fpCreateBackendContext(&backendInterface, FFX_EFFECT_SHAREDAPIBACKEND, nullptr, &effectContextId) == FFX_OK);

    FfxCreateResourceDescription createDescription{};
    createDescription.heapType                     = FFX_HEAP_TYPE_DEFAULT;
    createDescription.resourceDescription.type     = FFX_RESOURCE_TYPE_TEXTURE2D;
    createDescription.resourceDescription.format   = FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
    createDescription.resourceDescription.width    = barrierTestImageWidth;
    createDescription.resourceDescription.height   = barrierTestImageHeight;
    createDescription.resourceDescription.depth    = 1;
    createDescription.resourceDescription.mipCount = 1;
    createDescription.resourceDescription.flags    = FFX_RESOURCE_FLAGS_BUFFER_ALIASED;
    createDescription.resourceDescription.usage    = FFX_RESOURCE_USAGE_UAV;
    createDescription.initialState                 = FFX_RESOURCE_STATE_GENERIC_UAV;
    createDescription.name                         = "unit_test_buffer_aliased_image";
    createDescription.initData.type                = FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED;

    FfxResourceInternal resource{};
    UNIT_TEST_CHECK(backendInterface.fpCreateResource(&backendInterface, &createDescription, effectContextId, &resource) == FFX_OK);

    FfxGpuJobDescription clearJob{};
    clearJob.jobType                     = FFX_GPU_JOB_CLEAR_FLOAT;
    clearJob.clearJobDescriptor.target   = resource;
    clearJob.clearJobDescriptor.color[0] = 0.25f;
    clearJob.clearJobDescriptor.color[1] = 0.5f;
    clearJob.clearJobDescriptor.color[2] = 0.75f;
    clearJob.clearJobDescriptor.color[3] = 1.0f;
    UNIT_TEST_CHECK(backendInterface.fpScheduleGpuJob(&backendInterface, &clearJob) == FFX_OK);

    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(unit_test::vk::BeginCommandBuffer(vkContext, commandBuffer, &errorMessage));
    UNIT_TEST_CHECK(backendInterface.fpExecuteGpuJobs(&backendInterface, ffxGetCommandListVK(commandBuffer), effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(unit_test::vk::SubmitCommandBuffer(vkContext, commandBuffer, &errorMessage));

    const FfxResource clearedResource = backendInterface.fpGetResource(&backendInterface, resource);
    UNIT_TEST_CHECK((clearedResource.description.flags & FFX_RESOURCE_FLAGS_BUFFER_ALIASED) != 0);
    UNIT_TEST_CHECK(clearedResource.state == FFX_RESOURCE_STATE_COPY_DEST);

    // FfxResource exposes the image handle; the backend-owned alias buffer stays private.
    unit_test::vk::Image readbackImage{};
    readbackImage.image             = reinterpret_cast<VkImage>(clearedResource.resource);
    readbackImage.createInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    readbackImage.createInfo.extent = {barrierTestImageWidth, barrierTestImageHeight, 1};
    readbackImage.layout            = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    std::vector<uint8_t> readbackPixels;
    UNIT_TEST_CHECK(unit_test::vk::ReadbackColorImage(vkContext, readbackImage, readbackPixels, &errorMessage));
    UNIT_TEST_CHECK(readbackPixels.size() == barrierTestImageByteSize);
    constexpr std::array<uint8_t, 4> expectedColor{64, 128, 191, 255};
    for (uint32_t channel = 0; channel < expectedColor.size(); ++channel)
    {
        const int difference = static_cast<int>(readbackPixels[channel]) - expectedColor[channel];
        UNIT_TEST_CHECK(difference >= -1 && difference <= 1);
    }

    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, resource, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(backendInterface.fpDestroyBackendContext(&backendInterface, effectContextId) == FFX_OK);
    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

UNIT_TEST_CASE(backend_vk, sdk_resource_undefined_state_is_shared_across_effect_contexts)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    if (!InitVulkanWrapper(MakeDeviceContext(vkContext)))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("Vulkan wrapper initialization unsupported on this Vulkan runtime.");
    }

    FfxInterface         backendInterface{};
    std::vector<uint8_t> scratch;
    UNIT_TEST_CHECK(CreateBackendInterface(vkContext, backendInterface, scratch));

    uint32_t ownerEffectContextId  = 0;
    uint32_t firstEffectContextId  = 0;
    uint32_t secondEffectContextId = 0;
    UNIT_TEST_CHECK(backendInterface.fpCreateBackendContext(&backendInterface, FFX_EFFECT_SHAREDAPIBACKEND, nullptr, &ownerEffectContextId) == FFX_OK);
    UNIT_TEST_CHECK(backendInterface.fpCreateBackendContext(&backendInterface, ARM_EFFECT_OPTICALFLOW, nullptr, &firstEffectContextId) == FFX_OK);
    UNIT_TEST_CHECK(backendInterface.fpCreateBackendContext(&backendInterface, ARM_EFFECT_FRAMEINTERPOLATION, nullptr, &secondEffectContextId) == FFX_OK);

    FfxCreateResourceDescription createDescription{};
    createDescription.heapType                     = FFX_HEAP_TYPE_DEFAULT;
    createDescription.resourceDescription.type     = FFX_RESOURCE_TYPE_TEXTURE2D;
    createDescription.resourceDescription.format   = FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
    createDescription.resourceDescription.width    = 64;
    createDescription.resourceDescription.height   = 64;
    createDescription.resourceDescription.depth    = 1;
    createDescription.resourceDescription.mipCount = 1;
    createDescription.resourceDescription.flags    = FFX_RESOURCE_FLAGS_NONE;
    createDescription.resourceDescription.usage    = static_cast<FfxResourceUsage>(FFX_RESOURCE_USAGE_READ_ONLY | FFX_RESOURCE_USAGE_UAV);
    createDescription.initialState                 = FFX_RESOURCE_STATE_GENERIC_UAV;
    createDescription.name                         = "unit_test_shared_undefined_resource";
    createDescription.id                           = 1;
    createDescription.initData.type                = FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED;

    FfxResourceInternal ownerResource{};
    UNIT_TEST_CHECK(backendInterface.fpCreateResource(&backendInterface, &createDescription, ownerEffectContextId, &ownerResource) == FFX_OK);

    const FfxResource exportedResource = backendInterface.fpGetResource(&backendInterface, ownerResource);
    UNIT_TEST_CHECK((exportedResource.description.flags & FFX_RESOURCE_FLAGS_UNDEFINED) != 0);

    FfxResourceInternal firstRegisteredResource{};
    FfxResourceInternal secondRegisteredResource{};
    UNIT_TEST_CHECK(backendInterface.fpRegisterResource(&backendInterface, &exportedResource, firstEffectContextId, &firstRegisteredResource) == FFX_OK);
    UNIT_TEST_CHECK(backendInterface.fpRegisterResource(&backendInterface, &exportedResource, secondEffectContextId, &secondRegisteredResource) == FFX_OK);
    UNIT_TEST_CHECK(firstRegisteredResource.internalIndex != ownerResource.internalIndex);
    UNIT_TEST_CHECK(secondRegisteredResource.internalIndex != ownerResource.internalIndex);
    UNIT_TEST_CHECK(firstRegisteredResource.internalIndex != secondRegisteredResource.internalIndex);

    FfxGpuJobDescription barrierJob{};
    barrierJob.jobType                    = FFX_GPU_JOB_BARRIER;
    barrierJob.barrierDescriptor.resource = firstRegisteredResource;
    barrierJob.barrierDescriptor.newState = FFX_RESOURCE_STATE_COPY_DEST;
    UNIT_TEST_CHECK(backendInterface.fpScheduleGpuJob(&backendInterface, &barrierJob) == FFX_OK);

    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(unit_test::vk::BeginCommandBuffer(vkContext, commandBuffer, &errorMessage));
    UNIT_TEST_CHECK(backendInterface.fpExecuteGpuJobs(&backendInterface, ffxGetCommandListVK(commandBuffer), firstEffectContextId) == FFX_OK);
    UNIT_TEST_CHECK(backendInterface.fpUnregisterResources(&backendInterface, ffxGetCommandListVK(commandBuffer), firstEffectContextId) == FFX_OK);

    const FfxResource ownerAfterFirstUse = backendInterface.fpGetResource(&backendInterface, ownerResource);
    UNIT_TEST_CHECK((ownerAfterFirstUse.description.flags & FFX_RESOURCE_FLAGS_UNDEFINED) == 0);
    UNIT_TEST_CHECK(ownerAfterFirstUse.state == FFX_RESOURCE_STATE_GENERIC_UAV);

    const FfxResource secondRegistrationAfterFirstUse = backendInterface.fpGetResource(&backendInterface, secondRegisteredResource);
    UNIT_TEST_CHECK((secondRegistrationAfterFirstUse.description.flags & FFX_RESOURCE_FLAGS_UNDEFINED) == 0);

    barrierJob.barrierDescriptor.resource = secondRegisteredResource;
    barrierJob.barrierDescriptor.newState = FFX_RESOURCE_STATE_COMPUTE_READ;
    UNIT_TEST_CHECK(backendInterface.fpScheduleGpuJob(&backendInterface, &barrierJob) == FFX_OK);
    UNIT_TEST_CHECK(backendInterface.fpExecuteGpuJobs(&backendInterface, ffxGetCommandListVK(commandBuffer), secondEffectContextId) == FFX_OK);
    UNIT_TEST_CHECK(backendInterface.fpUnregisterResources(&backendInterface, ffxGetCommandListVK(commandBuffer), secondEffectContextId) == FFX_OK);
    UNIT_TEST_CHECK(unit_test::vk::SubmitCommandBuffer(vkContext, commandBuffer, &errorMessage));

    UNIT_TEST_CHECK(backendInterface.fpDestroyBackendContext(&backendInterface, secondEffectContextId) == FFX_OK);
    UNIT_TEST_CHECK(backendInterface.fpDestroyBackendContext(&backendInterface, firstEffectContextId) == FFX_OK);
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, ownerResource, ownerEffectContextId) == FFX_OK);
    UNIT_TEST_CHECK(backendInterface.fpDestroyBackendContext(&backendInterface, ownerEffectContextId) == FFX_OK);

    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

UNIT_TEST_CASE(backend_vk, layer_property_enumeration_respects_capacity)
{
    uint32_t count;
    UNIT_TEST_CHECK(EnumerateNGLayerProperties("VK_LAYER_ARM_NG", &count, nullptr) == VK_SUCCESS);
    UNIT_TEST_CHECK(count == 1);

    std::array<unsigned char, sizeof(VkLayerProperties)> original;
    original.fill(0xa5);
    VkLayerProperties properties;
    std::memcpy(&properties, original.data(), original.size());
    count = 0;
    UNIT_TEST_CHECK(EnumerateNGLayerProperties("VK_LAYER_ARM_NG", &count, &properties) == VK_INCOMPLETE);
    UNIT_TEST_CHECK(count == 0);
    UNIT_TEST_CHECK(std::memcmp(&properties, original.data(), original.size()) == 0);

    count = 1;
    UNIT_TEST_CHECK(EnumerateNGLayerProperties("VK_LAYER_ARM_NG", &count, &properties) == VK_SUCCESS);
    UNIT_TEST_CHECK(count == 1);
    UNIT_TEST_CHECK(std::string(properties.layerName) == "VK_LAYER_ARM_NG");
    return true;
}

UNIT_TEST_CASE(backend_vk, gpu_job_copy_image_mip_extents_layers_and_2d_3d)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    if (!InitVulkanWrapper(MakeDeviceContext(vkContext)))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("Vulkan wrapper initialization unsupported on this Vulkan runtime.");
    }

    FfxInterface         backendInterface{};
    std::vector<uint8_t> scratch;
    UNIT_TEST_CHECK(CreateBackendInterface(vkContext, backendInterface, scratch));

    uint32_t effectContextId = 0;
    UNIT_TEST_CHECK(backendInterface.fpCreateBackendContext(&backendInterface, FFX_EFFECT_SHAREDAPIBACKEND, nullptr, &effectContextId) == FFX_OK);

    const auto createImageResource = [&](FfxResourceType      type,
                                         FfxSurfaceFormat     format,
                                         uint32_t             width,
                                         uint32_t             height,
                                         uint32_t             depth,
                                         uint32_t             mipCount,
                                         const char*          name,
                                         FfxResourceInternal& outResource) {
        FfxCreateResourceDescription desc{};
        desc.heapType                     = FFX_HEAP_TYPE_DEFAULT;
        desc.resourceDescription.type     = type;
        desc.resourceDescription.format   = format;
        desc.resourceDescription.width    = width;
        desc.resourceDescription.height   = height;
        desc.resourceDescription.depth    = depth;
        desc.resourceDescription.mipCount = mipCount;
        desc.resourceDescription.usage    = FFX_RESOURCE_USAGE_UAV;
        desc.initialState                 = FFX_RESOURCE_STATE_GENERIC_UAV;
        desc.name                         = name;
        desc.initData.type                = FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED;
        return backendInterface.fpCreateResource(&backendInterface, &desc, effectContextId, &outResource) == FFX_OK;
    };

    const auto runImageCopy = [&](FfxResourceInternal src, FfxResourceInternal dst, FfxCopyJobMode mode, FfxErrorCode expectedCode) {
        gCopyCommandRecorder.Reset();
        FfxGpuJobDescription copyJob{};
        copyJob.jobType                    = FFX_GPU_JOB_COPY;
        copyJob.copyJobDescriptor.src      = src;
        copyJob.copyJobDescriptor.dst      = dst;
        copyJob.copyJobDescriptor.copyMode = mode;
        UNIT_TEST_CHECK(backendInterface.fpScheduleGpuJob(&backendInterface, &copyJob) == FFX_OK);

        VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
        UNIT_TEST_CHECK(unit_test::vk::BeginCommandBuffer(vkContext, commandBuffer, &errorMessage));
        const FfxErrorCode result = backendInterface.fpExecuteGpuJobs(&backendInterface, ffxGetCommandListVK(commandBuffer), effectContextId);
        UNIT_TEST_CHECK(result == expectedCode);
        UNIT_TEST_CHECK(unit_test::vk::SubmitCommandBuffer(vkContext, commandBuffer, &errorMessage));
        return true;
    };

    FfxResourceInternal img2DArraySrc{};
    FfxResourceInternal img2DArrayDst{};
    FfxResourceInternal img3DSrc{};
    FfxResourceInternal img3DDst{};
    FfxResourceInternal img2DSingle{};
    FfxResourceInternal img3DSingle{};
    FfxResourceInternal img2DArray4{};
    FfxResourceInternal img3DDepth4{};
    FfxResourceInternal img1D{};

    UNIT_TEST_CHECK(createImageResource(FFX_RESOURCE_TYPE_TEXTURE2D, FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, 7, 5, 3, 3, "copy_2d_array_src", img2DArraySrc));
    UNIT_TEST_CHECK(createImageResource(FFX_RESOURCE_TYPE_TEXTURE2D, FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, 7, 5, 3, 3, "copy_2d_array_dst", img2DArrayDst));
    UNIT_TEST_CHECK(createImageResource(FFX_RESOURCE_TYPE_TEXTURE3D, FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, 7, 5, 6, 3, "copy_3d_src", img3DSrc));
    UNIT_TEST_CHECK(createImageResource(FFX_RESOURCE_TYPE_TEXTURE3D, FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, 5, 6, 4, 3, "copy_3d_dst", img3DDst));
    UNIT_TEST_CHECK(createImageResource(FFX_RESOURCE_TYPE_TEXTURE2D, FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, 8, 6, 1, 1, "copy_2d_single", img2DSingle));
    UNIT_TEST_CHECK(createImageResource(FFX_RESOURCE_TYPE_TEXTURE3D, FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, 8, 6, 1, 1, "copy_3d_single", img3DSingle));
    UNIT_TEST_CHECK(createImageResource(FFX_RESOURCE_TYPE_TEXTURE2D, FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, 8, 6, 4, 2, "copy_2d_array4", img2DArray4));
    UNIT_TEST_CHECK(createImageResource(FFX_RESOURCE_TYPE_TEXTURE3D, FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, 8, 6, 4, 2, "copy_3d_depth4", img3DDepth4));
    UNIT_TEST_CHECK(createImageResource(FFX_RESOURCE_TYPE_TEXTURE1D, FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, 8, 1, 1, 1, "copy_1d", img1D));

    ScopedCopyCommandRecorder recorderScope;

    // Non-power-of-two multi-mip 2D array copy keeps layerCount constant and right-shifts width/height.
    UNIT_TEST_CHECK(runImageCopy(img2DArraySrc, img2DArrayDst, FFX_GPU_COPY_SRC_EXTENT, FFX_OK));
    UNIT_TEST_CHECK(gCopyCommandRecorder.copyImageCallCount == 1);
    UNIT_TEST_CHECK(gCopyCommandRecorder.imageCopies.size() == 3);
    const std::array<VkExtent3D, 3> expected2DMips{{{7, 5, 1}, {3, 2, 1}, {1, 1, 1}}};
    for (uint32_t mip = 0; mip < expected2DMips.size(); ++mip)
    {
        const VkImageCopy& region = gCopyCommandRecorder.imageCopies[mip];
        UNIT_TEST_CHECK(region.srcSubresource.mipLevel == mip && region.dstSubresource.mipLevel == mip);
        UNIT_TEST_CHECK(region.srcSubresource.layerCount == 3 && region.dstSubresource.layerCount == 3);
        UNIT_TEST_CHECK(region.extent.width == expected2DMips[mip].width && region.extent.height == expected2DMips[mip].height &&
                        region.extent.depth == expected2DMips[mip].depth);
    }

    // Non-power-of-two multi-mip 3D copy right-shifts spatial depth and keeps layerCount == 1.
    UNIT_TEST_CHECK(runImageCopy(img3DSrc, img3DDst, FFX_GPU_COPY_MIN_EXTENT, FFX_OK));
    UNIT_TEST_CHECK(gCopyCommandRecorder.copyImageCallCount == 1);
    UNIT_TEST_CHECK(gCopyCommandRecorder.imageCopies.size() == 3);
    const std::array<VkExtent3D, 3> expected3DMips{{{5, 5, 4}, {2, 2, 2}, {1, 1, 1}}};
    for (uint32_t mip = 0; mip < expected3DMips.size(); ++mip)
    {
        const VkImageCopy& region = gCopyCommandRecorder.imageCopies[mip];
        UNIT_TEST_CHECK(region.srcSubresource.layerCount == 1 && region.dstSubresource.layerCount == 1);
        UNIT_TEST_CHECK(region.extent.width == expected3DMips[mip].width && region.extent.height == expected3DMips[mip].height &&
                        region.extent.depth == expected3DMips[mip].depth);
    }

    // 2D-to-3D single-slice copy is permitted with extent.depth matching the 2D layerCount.
    UNIT_TEST_CHECK(runImageCopy(img2DSingle, img3DSingle, FFX_GPU_COPY_SRC_EXTENT, FFX_OK));
    UNIT_TEST_CHECK(gCopyCommandRecorder.copyImageCallCount == 1);
    UNIT_TEST_CHECK(gCopyCommandRecorder.imageCopies.size() == 1);
    UNIT_TEST_CHECK(gCopyCommandRecorder.imageCopies[0].srcSubresource.layerCount == 1);
    UNIT_TEST_CHECK(gCopyCommandRecorder.imageCopies[0].dstSubresource.layerCount == 1);
    UNIT_TEST_CHECK(gCopyCommandRecorder.imageCopies[0].extent.width == 8 && gCopyCommandRecorder.imageCopies[0].extent.height == 6 &&
                    gCopyCommandRecorder.imageCopies[0].extent.depth == 1);

    // 2D-array-to-3D multi-mip MIN_EXTENT copy clamps slice count to 3D mip depth.
    UNIT_TEST_CHECK(runImageCopy(img2DArray4, img3DDepth4, FFX_GPU_COPY_MIN_EXTENT, FFX_OK));
    UNIT_TEST_CHECK(gCopyCommandRecorder.copyImageCallCount == 1);
    UNIT_TEST_CHECK(gCopyCommandRecorder.imageCopies.size() == 2);
    UNIT_TEST_CHECK(gCopyCommandRecorder.imageCopies[0].srcSubresource.layerCount == 4 && gCopyCommandRecorder.imageCopies[0].dstSubresource.layerCount == 1 &&
                    gCopyCommandRecorder.imageCopies[0].extent.depth == 4);
    UNIT_TEST_CHECK(gCopyCommandRecorder.imageCopies[1].srcSubresource.layerCount == 2 && gCopyCommandRecorder.imageCopies[1].dstSubresource.layerCount == 1 &&
                    gCopyCommandRecorder.imageCopies[1].extent.depth == 2);

    // 3D-to-2D single-slice DST_EXTENT copy selects 1 slice from a deeper 3D source.
    UNIT_TEST_CHECK(runImageCopy(img3DDepth4, img2DSingle, FFX_GPU_COPY_DST_EXTENT, FFX_OK));
    UNIT_TEST_CHECK(gCopyCommandRecorder.copyImageCallCount == 1);
    UNIT_TEST_CHECK(gCopyCommandRecorder.imageCopies.size() == 1);
    UNIT_TEST_CHECK(gCopyCommandRecorder.imageCopies[0].srcSubresource.layerCount == 1 && gCopyCommandRecorder.imageCopies[0].dstSubresource.layerCount == 1 &&
                    gCopyCommandRecorder.imageCopies[0].extent.depth == 1);

    // Negative: SRC_EXTENT out of bounds must fail before recording any vkCmdCopyImage.
    UNIT_TEST_CHECK(runImageCopy(img3DSrc, img3DDst, FFX_GPU_COPY_SRC_EXTENT, FFX_ERROR_INVALID_ARGUMENT));
    UNIT_TEST_CHECK(gCopyCommandRecorder.copyImageCallCount == 0);

    // Negative: 2D array (4 layers) -> 3D (mip 1 depth 2) with SRC_EXTENT overflows mip 1 depth.
    UNIT_TEST_CHECK(runImageCopy(img2DArray4, img3DDepth4, FFX_GPU_COPY_SRC_EXTENT, FFX_ERROR_INVALID_ARGUMENT));
    UNIT_TEST_CHECK(gCopyCommandRecorder.copyImageCallCount == 0);

    // Negative: incompatible 1D -> 2D image copy must be rejected without recording.
    UNIT_TEST_CHECK(runImageCopy(img1D, img2DSingle, FFX_GPU_COPY_SRC_EXTENT, FFX_ERROR_INVALID_ARGUMENT));
    UNIT_TEST_CHECK(gCopyCommandRecorder.copyImageCallCount == 0);

    for (FfxResourceInternal resource : {img1D, img3DDepth4, img2DArray4, img3DSingle, img2DSingle, img3DDst, img3DSrc, img2DArrayDst, img2DArraySrc})
    {
        UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, resource, effectContextId) == FFX_OK);
    }
    UNIT_TEST_CHECK(backendInterface.fpDestroyBackendContext(&backendInterface, effectContextId) == FFX_OK);
    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

UNIT_TEST_CASE(backend_vk, gpu_job_copy_buffer_to_image_alignment_and_bounds)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    if (!InitVulkanWrapper(MakeDeviceContext(vkContext)))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("Vulkan wrapper initialization unsupported on this Vulkan runtime.");
    }

    FfxInterface         backendInterface{};
    std::vector<uint8_t> scratch;
    UNIT_TEST_CHECK(CreateBackendInterface(vkContext, backendInterface, scratch));

    uint32_t effectContextId = 0;
    UNIT_TEST_CHECK(backendInterface.fpCreateBackendContext(&backendInterface, FFX_EFFECT_SHAREDAPIBACKEND, nullptr, &effectContextId) == FFX_OK);

    const auto createBufferResource = [&](uint32_t byteSize, const char* name, FfxResourceInternal& outResource) {
        FfxCreateResourceDescription desc{};
        desc.heapType                     = FFX_HEAP_TYPE_DEFAULT;
        desc.resourceDescription.type     = FFX_RESOURCE_TYPE_BUFFER;
        desc.resourceDescription.format   = FFX_SURFACE_FORMAT_UNKNOWN;
        desc.resourceDescription.width    = byteSize;
        desc.resourceDescription.height   = 1;
        desc.resourceDescription.depth    = 1;
        desc.resourceDescription.mipCount = 1;
        desc.resourceDescription.usage    = FFX_RESOURCE_USAGE_UAV;
        desc.initialState                 = FFX_RESOURCE_STATE_COPY_SRC;
        desc.name                         = name;
        desc.initData.type                = FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED;
        return backendInterface.fpCreateResource(&backendInterface, &desc, effectContextId, &outResource) == FFX_OK;
    };

    const auto createImageResource = [&](FfxSurfaceFormat     format,
                                         uint32_t             width,
                                         uint32_t             height,
                                         uint32_t             depth,
                                         FfxResourceUsage     usage,
                                         const char*          name,
                                         FfxResourceInternal& outResource) {
        FfxCreateResourceDescription desc{};
        desc.heapType                     = FFX_HEAP_TYPE_DEFAULT;
        desc.resourceDescription.type     = FFX_RESOURCE_TYPE_TEXTURE2D;
        desc.resourceDescription.format   = format;
        desc.resourceDescription.width    = width;
        desc.resourceDescription.height   = height;
        desc.resourceDescription.depth    = depth;
        desc.resourceDescription.mipCount = 1;
        desc.resourceDescription.usage    = usage;
        desc.initialState                 = FFX_RESOURCE_STATE_COPY_DEST;
        desc.name                         = name;
        desc.initData.type                = FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED;
        return backendInterface.fpCreateResource(&backendInterface, &desc, effectContextId, &outResource) == FFX_OK;
    };

    const auto runBufferToImageCopy = [&](FfxResourceInternal src, FfxResourceInternal dst, uint32_t srcOffset, FfxErrorCode expectedCode) {
        gCopyCommandRecorder.Reset();
        FfxGpuJobDescription copyJob{};
        copyJob.jobType                     = FFX_GPU_JOB_COPY;
        copyJob.copyJobDescriptor.src       = src;
        copyJob.copyJobDescriptor.dst       = dst;
        copyJob.copyJobDescriptor.srcOffset = srcOffset;
        UNIT_TEST_CHECK(backendInterface.fpScheduleGpuJob(&backendInterface, &copyJob) == FFX_OK);

        VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
        UNIT_TEST_CHECK(unit_test::vk::BeginCommandBuffer(vkContext, commandBuffer, &errorMessage));
        const FfxErrorCode result = backendInterface.fpExecuteGpuJobs(&backendInterface, ffxGetCommandListVK(commandBuffer), effectContextId);
        UNIT_TEST_CHECK(result == expectedCode);
        UNIT_TEST_CHECK(unit_test::vk::SubmitCommandBuffer(vkContext, commandBuffer, &errorMessage));
        return true;
    };

    FfxResourceInternal buf12{};
    FfxResourceInternal buf13{};
    FfxResourceInternal buf64{};
    FfxResourceInternal imgR8{};
    FfxResourceInternal imgRgba8Array{};
    FfxResourceInternal imgDepth16{};

    UNIT_TEST_CHECK(createBufferResource(12, "copy_buf_12", buf12));
    UNIT_TEST_CHECK(createBufferResource(13, "copy_buf_13", buf13));
    UNIT_TEST_CHECK(createBufferResource(64, "copy_buf_64", buf64));
    UNIT_TEST_CHECK(createImageResource(FFX_SURFACE_FORMAT_R8_UNORM, 4, 3, 1, FFX_RESOURCE_USAGE_UAV, "copy_img_r8", imgR8));
    UNIT_TEST_CHECK(createImageResource(FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, 2, 2, 3, FFX_RESOURCE_USAGE_UAV, "copy_img_rgba8_array", imgRgba8Array));
    UNIT_TEST_CHECK(createImageResource(FFX_SURFACE_FORMAT_R16_UNORM, 2, 2, 1, FFX_RESOURCE_USAGE_DEPTHTARGET, "copy_img_depth16", imgDepth16));

    ScopedCopyCommandRecorder recorderScope;

    // Positive: tightly packed R8_UNORM upload at srcOffset = 1 is valid on graphics/compute queues.
    UNIT_TEST_CHECK(runBufferToImageCopy(buf13, imgR8, 1, FFX_OK));
    UNIT_TEST_CHECK(gCopyCommandRecorder.copyBufferToImageCallCount == 1);
    UNIT_TEST_CHECK(gCopyCommandRecorder.bufferImageCopies.size() == 1);
    UNIT_TEST_CHECK(gCopyCommandRecorder.bufferImageCopies[0].bufferOffset == 1);
    UNIT_TEST_CHECK(gCopyCommandRecorder.bufferImageCopies[0].imageSubresource.layerCount == 1);
    UNIT_TEST_CHECK(gCopyCommandRecorder.bufferImageCopies[0].imageExtent.width == 4 && gCopyCommandRecorder.bufferImageCopies[0].imageExtent.height == 3 &&
                    gCopyCommandRecorder.bufferImageCopies[0].imageExtent.depth == 1);

    // Positive: RGBA8 2D array upload at 4-byte aligned srcOffset copies all array layers with extent.depth == 1.
    UNIT_TEST_CHECK(runBufferToImageCopy(buf64, imgRgba8Array, 4, FFX_OK));
    UNIT_TEST_CHECK(gCopyCommandRecorder.copyBufferToImageCallCount == 1);
    UNIT_TEST_CHECK(gCopyCommandRecorder.bufferImageCopies.size() == 1);
    UNIT_TEST_CHECK(gCopyCommandRecorder.bufferImageCopies[0].bufferOffset == 4);
    UNIT_TEST_CHECK(gCopyCommandRecorder.bufferImageCopies[0].imageSubresource.layerCount == 3);
    UNIT_TEST_CHECK(gCopyCommandRecorder.bufferImageCopies[0].imageExtent.width == 2 && gCopyCommandRecorder.bufferImageCopies[0].imageExtent.height == 2 &&
                    gCopyCommandRecorder.bufferImageCopies[0].imageExtent.depth == 1);

    // Negative: undersized buffer (srcOffset + 4*3 > 12) must fail before recording.
    UNIT_TEST_CHECK(runBufferToImageCopy(buf12, imgR8, 1, FFX_ERROR_INVALID_ARGUMENT));
    UNIT_TEST_CHECK(gCopyCommandRecorder.copyBufferToImageCallCount == 0);

    // Negative: unaligned srcOffset for 4-byte-per-pixel RGBA8 format must fail before recording.
    UNIT_TEST_CHECK(runBufferToImageCopy(buf64, imgRgba8Array, 2, FFX_ERROR_INVALID_ARGUMENT));
    UNIT_TEST_CHECK(gCopyCommandRecorder.copyBufferToImageCallCount == 0);

    // Negative: depth/stencil uploads require 4-byte offset alignment even for 2-byte D16_UNORM.
    UNIT_TEST_CHECK(runBufferToImageCopy(buf64, imgDepth16, 2, FFX_ERROR_INVALID_ARGUMENT));
    UNIT_TEST_CHECK(gCopyCommandRecorder.copyBufferToImageCallCount == 0);

    for (FfxResourceInternal resource : {imgDepth16, imgRgba8Array, imgR8, buf64, buf13, buf12})
    {
        UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, resource, effectContextId) == FFX_OK);
    }
    UNIT_TEST_CHECK(backendInterface.fpDestroyBackendContext(&backendInterface, effectContextId) == FFX_OK);
    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

UNIT_TEST_CASE(backend_vk, destroy_resource_partial_creation_rollback)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    ScopedResourceLifecycleHook hookScope;
    if (!InitVulkanWrapper(MakeDeviceContext(vkContext)))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("Vulkan wrapper initialization unsupported on this Vulkan runtime.");
    }

    FfxInterface         backendInterface{};
    std::vector<uint8_t> scratch;
    UNIT_TEST_CHECK(CreateBackendInterface(vkContext, backendInterface, scratch));

    uint32_t effectContextId = 0;
    UNIT_TEST_CHECK(backendInterface.fpCreateBackendContext(&backendInterface, FFX_EFFECT_SHAREDAPIBACKEND, nullptr, &effectContextId) == FFX_OK);

    // Populate pResourceViews[0].tensorView with a live tensor view so an uninitialized
    // tensorViewIndex == 0 on a failed sibling tensor would destroy this live view.
    FfxCreateResourceDescription tensorDesc{};
    tensorDesc.heapType                      = FFX_HEAP_TYPE_DEFAULT;
    tensorDesc.resourceDescription.type      = FFX_RESOURCE_TYPE_TENSOR;
    tensorDesc.resourceDescription.format    = FFX_SURFACE_FORMAT_R8_SINT;
    tensorDesc.resourceDescription.shapeSize = 4;
    tensorDesc.resourceDescription.batchSize = 1;
    tensorDesc.resourceDescription.height    = 4;
    tensorDesc.resourceDescription.width     = 4;
    tensorDesc.resourceDescription.channel   = 4;
    tensorDesc.resourceDescription.usage     = FFX_RESOURCE_USAGE_UAV;
    tensorDesc.initialState                  = FFX_RESOURCE_STATE_GENERIC_UAV;
    tensorDesc.name                          = "rollback_guard_tensor";
    tensorDesc.initData.type                 = FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED;

    FfxResourceInternal guardTensor{};
    UNIT_TEST_CHECK(backendInterface.fpCreateResource(&backendInterface, &tensorDesc, effectContextId, &guardTensor) == FFX_OK);
    const VkTensorARM     guardTensorHandle = gResourceLifecycleHook.lastCreatedTensor;
    const VkTensorViewARM guardTensorView   = gResourceLifecycleHook.lastCreatedTensorView;
    UNIT_TEST_CHECK(guardTensorHandle != VK_NULL_HANDLE);
    UNIT_TEST_CHECK(guardTensorView != VK_NULL_HANDLE);

    // Fail a second tensor before tensorViewIndex is assigned; rollback must not touch pResourceViews[0].tensorView.
    gResourceLifecycleHook.bindTensorMemoryCalls  = 0;
    gResourceLifecycleHook.bindTensorMemoryResult = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    tensorDesc.name                               = "rollback_tensor";

    FfxResourceInternal partialTensor{};
    UNIT_TEST_CHECK(backendInterface.fpCreateResource(&backendInterface, &tensorDesc, effectContextId, &partialTensor) == FFX_ERROR_BACKEND_API_ERROR);
    UNIT_TEST_CHECK(gResourceLifecycleHook.bindTensorMemoryCalls == 1);
    const VkTensorARM partialTensorHandle = gResourceLifecycleHook.lastCreatedTensor;
    UNIT_TEST_CHECK(partialTensorHandle != VK_NULL_HANDLE && partialTensorHandle != guardTensorHandle);

    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, partialTensor, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyTensorViewCalls == 0);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyTensorCalls == 1);
    UNIT_TEST_CHECK(gResourceLifecycleHook.lastDestroyedTensor == partialTensorHandle);

    // Repeated cleanup of the rolled-back tensor must be a safe no-op.
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, partialTensor, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyTensorViewCalls == 0);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyTensorCalls == 1);

    // Fail a third tensor during vkCreateTensorViewARM (after tensorViewIndex is reserved, while the view slot stays null).
    gResourceLifecycleHook.bindTensorMemoryCalls  = 0;
    gResourceLifecycleHook.bindTensorMemoryResult = VK_SUCCESS;
    gResourceLifecycleHook.createTensorViewResult = VK_ERROR_OUT_OF_HOST_MEMORY;
    tensorDesc.name                               = "rollback_tensor_view_failure";

    FfxResourceInternal partialTensorView{};
    UNIT_TEST_CHECK(backendInterface.fpCreateResource(&backendInterface, &tensorDesc, effectContextId, &partialTensorView) == FFX_ERROR_BACKEND_API_ERROR);
    UNIT_TEST_CHECK(gResourceLifecycleHook.bindTensorMemoryCalls == 1);
    const VkTensorARM partialTensorViewHandle = gResourceLifecycleHook.lastCreatedTensor;
    UNIT_TEST_CHECK(partialTensorViewHandle != VK_NULL_HANDLE && partialTensorViewHandle != guardTensorHandle &&
                    partialTensorViewHandle != partialTensorHandle);

    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, partialTensorView, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyTensorViewCalls == 0);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyTensorCalls == 2);
    UNIT_TEST_CHECK(gResourceLifecycleHook.lastDestroyedTensor == partialTensorViewHandle);

    // Repeated cleanup of the tensor whose view creation failed must also be a safe no-op.
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, partialTensorView, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyTensorViewCalls == 0);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyTensorCalls == 2);

    gResourceLifecycleHook.createTensorViewResult = VK_SUCCESS;

    // Guard tensor's view at slot 0 must still be alive and destroyed exactly once when the guard tensor is destroyed.
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, guardTensor, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyTensorViewCalls == 1);
    UNIT_TEST_CHECK(gResourceLifecycleHook.lastDestroyedTensorView == guardTensorView);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyTensorCalls == 3);
    UNIT_TEST_CHECK(gResourceLifecycleHook.lastDestroyedTensor == guardTensorHandle);
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, guardTensor, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyTensorViewCalls == 1);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyTensorCalls == 3);

    // Create a live image resource with SRV + 2 UAV mips to verify sibling image rollbacks leave its views intact.
    FfxCreateResourceDescription imageDesc{};
    imageDesc.heapType                     = FFX_HEAP_TYPE_DEFAULT;
    imageDesc.resourceDescription.type     = FFX_RESOURCE_TYPE_TEXTURE2D;
    imageDesc.resourceDescription.format   = FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
    imageDesc.resourceDescription.width    = 8;
    imageDesc.resourceDescription.height   = 8;
    imageDesc.resourceDescription.depth    = 1;
    imageDesc.resourceDescription.mipCount = 2;
    imageDesc.resourceDescription.usage    = FFX_RESOURCE_USAGE_UAV;
    imageDesc.initialState                 = FFX_RESOURCE_STATE_GENERIC_UAV;
    imageDesc.name                         = "rollback_guard_image";
    imageDesc.initData.type                = FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED;

    FfxResourceInternal guardImage{};
    UNIT_TEST_CHECK(backendInterface.fpCreateResource(&backendInterface, &imageDesc, effectContextId, &guardImage) == FFX_OK);

    // Fail image creation on SRV creation (after srvViewIndex is allocated, before imageView handle is written).
    gResourceLifecycleHook.createImageViewCalls  = 0;
    gResourceLifecycleHook.destroyImageViewCalls = 0;
    gResourceLifecycleHook.failCreateImageViewAt = 1;

    FfxResourceInternal partialSrvImage{};
    imageDesc.name = "rollback_partial_srv_image";
    UNIT_TEST_CHECK(backendInterface.fpCreateResource(&backendInterface, &imageDesc, effectContextId, &partialSrvImage) == FFX_ERROR_BACKEND_API_ERROR);
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, partialSrvImage, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyImageViewCalls == 0);
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, partialSrvImage, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyImageViewCalls == 0);

    // Fail image creation on the 2nd UAV mip (SRV + 1st UAV mip already created).
    gResourceLifecycleHook.createImageViewCalls  = 0;
    gResourceLifecycleHook.destroyImageViewCalls = 0;
    gResourceLifecycleHook.failCreateImageViewAt = 3;

    FfxResourceInternal partialUavImage{};
    imageDesc.name = "rollback_partial_uav_image";
    UNIT_TEST_CHECK(backendInterface.fpCreateResource(&backendInterface, &imageDesc, effectContextId, &partialUavImage) == FFX_ERROR_BACKEND_API_ERROR);
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, partialUavImage, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyImageViewCalls == 2);
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, partialUavImage, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyImageViewCalls == 2);

    // Guard image must still have all 3 views (1 SRV + 2 UAV mips) intact and destroy cleanly once.
    gResourceLifecycleHook.failCreateImageViewAt = 0;
    gResourceLifecycleHook.destroyImageViewCalls = 0;
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, guardImage, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyImageViewCalls == 3);
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, guardImage, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyImageViewCalls == 3);

    UNIT_TEST_CHECK(backendInterface.fpDestroyBackendContext(&backendInterface, effectContextId) == FFX_OK);
    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

UNIT_TEST_CASE(backend_vk, destroy_resource_repeated_calls_idempotent)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    ScopedResourceLifecycleHook hookScope;
    if (!InitVulkanWrapper(MakeDeviceContext(vkContext)))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("Vulkan wrapper initialization unsupported on this Vulkan runtime.");
    }

    FfxInterface         backendInterface{};
    std::vector<uint8_t> scratch;
    UNIT_TEST_CHECK(CreateBackendInterface(vkContext, backendInterface, scratch));

    uint32_t effectContextId = 0;
    UNIT_TEST_CHECK(backendInterface.fpCreateBackendContext(&backendInterface, FFX_EFFECT_SHAREDAPIBACKEND, nullptr, &effectContextId) == FFX_OK);

    // Populate pResourceViews[0].imageView with a live guard image SRV so a regression
    // resetting a destroyed sibling image's srvViewIndex to 0 would destroy this live SRV.
    FfxCreateResourceDescription imageDesc{};
    imageDesc.heapType                     = FFX_HEAP_TYPE_DEFAULT;
    imageDesc.resourceDescription.type     = FFX_RESOURCE_TYPE_TEXTURE2D;
    imageDesc.resourceDescription.format   = FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
    imageDesc.resourceDescription.width    = 8;
    imageDesc.resourceDescription.height   = 8;
    imageDesc.resourceDescription.depth    = 1;
    imageDesc.resourceDescription.mipCount = 2;
    imageDesc.resourceDescription.usage    = FFX_RESOURCE_USAGE_UAV;
    imageDesc.initialState                 = FFX_RESOURCE_STATE_GENERIC_UAV;
    imageDesc.name                         = "repeated_destroy_guard_image";
    imageDesc.initData.type                = FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED;

    FfxResourceInternal guardImage{};
    UNIT_TEST_CHECK(backendInterface.fpCreateResource(&backendInterface, &imageDesc, effectContextId, &guardImage) == FFX_OK);

    imageDesc.name = "repeated_destroy_sibling_image";
    FfxResourceInternal siblingImage{};
    UNIT_TEST_CHECK(backendInterface.fpCreateResource(&backendInterface, &imageDesc, effectContextId, &siblingImage) == FFX_OK);

    // Destroying siblingImage twice must destroy its 3 views (1 SRV + 2 UAV mips) once without touching slot 0.
    gResourceLifecycleHook.destroyImageViewCalls = 0;
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, siblingImage, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyImageViewCalls == 3);
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, siblingImage, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyImageViewCalls == 3);

    // Guard image's slot 0 SRV and UAV mips must remain intact until guardImage is destroyed.
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, guardImage, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyImageViewCalls == 6);
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, guardImage, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyImageViewCalls == 6);

    FfxCreateResourceDescription tensorDesc{};
    tensorDesc.heapType                      = FFX_HEAP_TYPE_DEFAULT;
    tensorDesc.resourceDescription.type      = FFX_RESOURCE_TYPE_TENSOR;
    tensorDesc.resourceDescription.format    = FFX_SURFACE_FORMAT_R8_SINT;
    tensorDesc.resourceDescription.shapeSize = 4;
    tensorDesc.resourceDescription.batchSize = 1;
    tensorDesc.resourceDescription.height    = 4;
    tensorDesc.resourceDescription.width     = 4;
    tensorDesc.resourceDescription.channel   = 4;
    tensorDesc.resourceDescription.usage     = FFX_RESOURCE_USAGE_UAV;
    tensorDesc.initialState                  = FFX_RESOURCE_STATE_GENERIC_UAV;
    tensorDesc.name                          = "repeated_destroy_tensor";
    tensorDesc.initData.type                 = FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED;

    FfxResourceInternal tensorResource{};
    UNIT_TEST_CHECK(backendInterface.fpCreateResource(&backendInterface, &tensorDesc, effectContextId, &tensorResource) == FFX_OK);

    // First destroy releases the tensor view and tensor once; second destroy must not index pResourceViews[-1].
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, tensorResource, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyTensorViewCalls == 1);
    UNIT_TEST_CHECK(gResourceLifecycleHook.lastDestroyedTensorView == gResourceLifecycleHook.lastCreatedTensorView);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyTensorCalls == 1);
    UNIT_TEST_CHECK(gResourceLifecycleHook.lastDestroyedTensor == gResourceLifecycleHook.lastCreatedTensor);

    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, tensorResource, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyTensorViewCalls == 1);
    UNIT_TEST_CHECK(gResourceLifecycleHook.destroyTensorCalls == 1);

    UNIT_TEST_CHECK(backendInterface.fpDestroyBackendContext(&backendInterface, effectContextId) == FFX_OK);
    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

UNIT_TEST_CASE(backend_vk, depth_stencil_barrier_aspect_and_layout_mapping)
{
    // Verify FFX_API_RESOURCE_STATE_DEPTH_STENCIL_READ and FFX_RESOURCE_STATE_DEPTH_STENCIL_READ
    // share bit 12 1:1 while host-only FFX_RESOURCE_STATE_DEPTH_ATTACHEMENT uses bit 15.
    static_assert(static_cast<uint32_t>(FFX_API_RESOURCE_STATE_DEPTH_STENCIL_READ) == (1u << 12));
    static_assert(static_cast<uint32_t>(FFX_RESOURCE_STATE_DEPTH_STENCIL_READ) == (1u << 12));
    static_assert(static_cast<uint32_t>(FFX_RESOURCE_STATE_DEPTH_ATTACHEMENT) == (1u << 15));
    {
        FfxApiResource apiRes{};
        apiRes.state           = FFX_API_RESOURCE_STATE_DEPTH_STENCIL_READ;
        const FfxResource host = ffxApiToResource(apiRes);
        UNIT_TEST_CHECK(host.state == FFX_RESOURCE_STATE_DEPTH_STENCIL_READ);
        UNIT_TEST_CHECK(host.state != FFX_RESOURCE_STATE_DEPTH_ATTACHEMENT);
        const FfxApiResource roundTrip = ffxApiFromResource(host);
        UNIT_TEST_CHECK(roundTrip.state == FFX_API_RESOURCE_STATE_DEPTH_STENCIL_READ);
    }

    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    if (!InitVulkanWrapper(MakeDeviceContext(vkContext)))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("Vulkan wrapper initialization unsupported on this Vulkan runtime.");
    }

    const auto supportsDepthStencilSampled = [&](VkFormat format) {
        VkFormatProperties props{};
        VulkanWrapper().vkGetPhysicalDeviceFormatProperties(vkContext.physicalDevice, format, &props);
        const VkFormatFeatureFlags required = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        return (props.optimalTilingFeatures & required) == required;
    };

    const auto pickSupportedFormat = [&](std::initializer_list<VkFormat> candidates) {
        for (VkFormat candidate : candidates)
        {
            if (supportsDepthStencilSampled(candidate))
            {
                return candidate;
            }
        }
        return VK_FORMAT_UNDEFINED;
    };

    const VkFormat depthOnlyFormat = pickSupportedFormat({VK_FORMAT_D32_SFLOAT, VK_FORMAT_D16_UNORM, VK_FORMAT_X8_D24_UNORM_PACK32});
    const VkFormat combinedFormat  = pickSupportedFormat({VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D16_UNORM_S8_UINT});
    if (depthOnlyFormat == VK_FORMAT_UNDEFINED || combinedFormat == VK_FORMAT_UNDEFINED)
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_SKIP("Device does not support sampled depth-only and combined depth/stencil formats.");
    }

    FfxInterface         backendInterface{};
    std::vector<uint8_t> scratch;
    UNIT_TEST_CHECK(CreateBackendInterface(vkContext, backendInterface, scratch));

    FfxEffectBindlessConfig bindlessConfig{};
    bindlessConfig.maxTextureSrvs = 4;

    uint32_t effectContextId = 0;
    UNIT_TEST_CHECK(backendInterface.fpCreateBackendContext(&backendInterface, FFX_EFFECT_SHAREDAPIBACKEND, &bindlessConfig, &effectContextId) == FFX_OK);

    constexpr uint32_t depthTestExtent = 16;

    struct DepthStencilImage
    {
        VkImage            image      = VK_NULL_HANDLE;
        VkDeviceMemory     memory     = VK_NULL_HANDLE;
        VkImageCreateInfo  createInfo = {};
        VkImageAspectFlags fullAspect = VK_IMAGE_ASPECT_NONE;
    };

    const auto createExternalImage = [&](VkFormat format, VkImageAspectFlags fullAspect, DepthStencilImage& outImg) {
        outImg.fullAspect               = fullAspect;
        outImg.createInfo               = {};
        outImg.createInfo.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        outImg.createInfo.imageType     = VK_IMAGE_TYPE_2D;
        outImg.createInfo.format        = format;
        outImg.createInfo.extent        = {depthTestExtent, depthTestExtent, 1};
        outImg.createInfo.mipLevels     = 1;
        outImg.createInfo.arrayLayers   = 1;
        outImg.createInfo.samples       = VK_SAMPLE_COUNT_1_BIT;
        outImg.createInfo.tiling        = VK_IMAGE_TILING_OPTIMAL;
        outImg.createInfo.usage         = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        outImg.createInfo.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
        outImg.createInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        if (VulkanWrapper().vkCreateImage(vkContext.device, &outImg.createInfo, nullptr, &outImg.image) != VK_SUCCESS)
        {
            return false;
        }

        VkMemoryRequirements memReqs{};
        VulkanWrapper().vkGetImageMemoryRequirements(vkContext.device, outImg.image, &memReqs);

        VkPhysicalDeviceMemoryProperties memProps{};
        VulkanWrapper().vkGetPhysicalDeviceMemoryProperties(vkContext.physicalDevice, &memProps);
        uint32_t memoryTypeIndex = UINT32_MAX;
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i)
        {
            if ((memReqs.memoryTypeBits & (1u << i)) != 0 && (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0)
            {
                memoryTypeIndex = i;
                break;
            }
        }
        if (memoryTypeIndex == UINT32_MAX)
        {
            return false;
        }

        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize  = memReqs.size;
        allocInfo.memoryTypeIndex = memoryTypeIndex;
        if (VulkanWrapper().vkAllocateMemory(vkContext.device, &allocInfo, nullptr, &outImg.memory) != VK_SUCCESS)
        {
            return false;
        }
        return VulkanWrapper().vkBindImageMemory(vkContext.device, outImg.image, outImg.memory, 0) == VK_SUCCESS;
    };

    const auto destroyExternalImage = [&](DepthStencilImage& img) {
        if (img.image != VK_NULL_HANDLE)
        {
            VulkanWrapper().vkDestroyImage(vkContext.device, img.image, nullptr);
            img.image = VK_NULL_HANDLE;
        }
        if (img.memory != VK_NULL_HANDLE)
        {
            VulkanWrapper().vkFreeMemory(vkContext.device, img.memory, nullptr);
            img.memory = VK_NULL_HANDLE;
        }
    };

    const auto transitionExternalImage = [&](const DepthStencilImage& img, VkImageLayout oldLayout, VkImageLayout newLayout) {
        VkCommandBuffer cmdBuffer = VK_NULL_HANDLE;
        UNIT_TEST_CHECK(unit_test::vk::BeginCommandBuffer(vkContext, cmdBuffer, &errorMessage));

        VkImageMemoryBarrier2 barrier{};
        barrier.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        barrier.srcStageMask        = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        barrier.srcAccessMask       = VK_ACCESS_2_NONE;
        barrier.dstStageMask        = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        barrier.dstAccessMask       = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        barrier.oldLayout           = oldLayout;
        barrier.newLayout           = newLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image               = img.image;
        barrier.subresourceRange    = {img.fullAspect, 0, 1, 0, 1};

        VkDependencyInfo depInfo{};
        depInfo.sType                   = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        depInfo.imageMemoryBarrierCount = 1;
        depInfo.pImageMemoryBarriers    = &barrier;
        VulkanWrapper().vkCmdPipelineBarrier2(cmdBuffer, &depInfo);

        UNIT_TEST_CHECK(unit_test::vk::SubmitCommandBuffer(vkContext, cmdBuffer, &errorMessage));
        return true;
    };

    DepthStencilImage depthOnlyImg{};
    DepthStencilImage combinedImg{};
    DepthStencilImage stencilOnlyImg{};
    const bool        hasStencilOnly = supportsDepthStencilSampled(VK_FORMAT_S8_UINT);

    UNIT_TEST_CHECK(createExternalImage(depthOnlyFormat, VK_IMAGE_ASPECT_DEPTH_BIT, depthOnlyImg));
    UNIT_TEST_CHECK(createExternalImage(combinedFormat, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, combinedImg));
    if (hasStencilOnly)
    {
        UNIT_TEST_CHECK(createExternalImage(VK_FORMAT_S8_UINT, VK_IMAGE_ASPECT_STENCIL_BIT, stencilOnlyImg));
    }

    const auto runBarrierCase = [&](const DepthStencilImage& img,
                                    FfxResourceStates        initialState,
                                    VkImageLayout            expectedInitialLayout,
                                    VkAccessFlags2           expectedInitialAccess,
                                    VkPipelineStageFlags2    expectedInitialStages,
                                    VkImageAspectFlags       expectedViewAspect,
                                    const char*              name) {
        const FfxResourceDescription desc = ffxGetImageResourceDescriptionVK(img.image, img.createInfo, FFX_RESOURCE_USAGE_READ_ONLY);
        const FfxResource            res  = ffxGetResourceVK(reinterpret_cast<void*>(img.image), desc, name, initialState);

        ScopedBarrierAndViewRecorder recorderScope;

        FfxResourceInternal internalRes{};
        UNIT_TEST_CHECK(backendInterface.fpRegisterResource(&backendInterface, &res, effectContextId, &internalRes) == FFX_OK);
        bool sawMatchingView = false;
        for (const VkImageViewCreateInfo& viewInfo : gBarrierAndViewRecorder.imageViews)
        {
            if (viewInfo.image == img.image)
            {
                UNIT_TEST_CHECK(viewInfo.subresourceRange.aspectMask == expectedViewAspect);
                sawMatchingView = true;
            }
        }
        UNIT_TEST_CHECK(sawMatchingView);

        FfxGpuJobDescription barrierJob{};
        barrierJob.jobType                    = FFX_GPU_JOB_BARRIER;
        barrierJob.barrierDescriptor.resource = internalRes;
        barrierJob.barrierDescriptor.newState = FFX_RESOURCE_STATE_COMPUTE_READ;
        UNIT_TEST_CHECK(backendInterface.fpScheduleGpuJob(&backendInterface, &barrierJob) == FFX_OK);

        VkCommandBuffer cmdBuffer = VK_NULL_HANDLE;
        UNIT_TEST_CHECK(unit_test::vk::BeginCommandBuffer(vkContext, cmdBuffer, &errorMessage));
        UNIT_TEST_CHECK(backendInterface.fpExecuteGpuJobs(&backendInterface, ffxGetCommandListVK(cmdBuffer), effectContextId) == FFX_OK);
        UNIT_TEST_CHECK(backendInterface.fpUnregisterResources(&backendInterface, ffxGetCommandListVK(cmdBuffer), effectContextId) == FFX_OK);
        UNIT_TEST_CHECK(unit_test::vk::SubmitCommandBuffer(vkContext, cmdBuffer, &errorMessage));

        const VkImageMemoryBarrier2* toComputeRead = nullptr;
        const VkImageMemoryBarrier2* restore       = nullptr;
        for (const VkImageMemoryBarrier2& barrier : gBarrierAndViewRecorder.imageBarriers)
        {
            if (barrier.image != img.image)
            {
                continue;
            }
            if (barrier.oldLayout == expectedInitialLayout && barrier.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
            {
                toComputeRead = &barrier;
            }
            else if (barrier.oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && barrier.newLayout == expectedInitialLayout)
            {
                restore = &barrier;
            }
        }

        UNIT_TEST_CHECK(toComputeRead != nullptr);
        UNIT_TEST_CHECK(toComputeRead->subresourceRange.aspectMask == img.fullAspect);
        UNIT_TEST_CHECK(toComputeRead->srcAccessMask == expectedInitialAccess);
        UNIT_TEST_CHECK(toComputeRead->srcStageMask == expectedInitialStages);

        UNIT_TEST_CHECK(restore != nullptr);
        UNIT_TEST_CHECK(restore->subresourceRange.aspectMask == img.fullAspect);
        UNIT_TEST_CHECK(restore->dstAccessMask == expectedInitialAccess);
        UNIT_TEST_CHECK(restore->dstStageMask == expectedInitialStages);
        return true;
    };

    const VkAccessFlags2        expectedDepthReadAccess = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT;
    const VkPipelineStageFlags2 expectedDepthReadStages = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                                                          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    const VkAccessFlags2        expectedDepthAttachAccess = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    const VkPipelineStageFlags2 expectedDepthAttachStages = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;

    // 1. Depth-only image in DEPTH_STENCIL_READ_ONLY_OPTIMAL.
    UNIT_TEST_CHECK(transitionExternalImage(depthOnlyImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL));
    UNIT_TEST_CHECK(runBarrierCase(depthOnlyImg,
                                   FFX_RESOURCE_STATE_DEPTH_STENCIL_READ,
                                   VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                                   expectedDepthReadAccess,
                                   expectedDepthReadStages,
                                   VK_IMAGE_ASPECT_DEPTH_BIT,
                                   "depth_only_read"));

    // 2. Combined depth/stencil image in DEPTH_STENCIL_READ_ONLY_OPTIMAL:
    //    barrier uses DEPTH|STENCIL, while SRV image view stays single-aspect DEPTH.
    UNIT_TEST_CHECK(transitionExternalImage(combinedImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL));
    UNIT_TEST_CHECK(runBarrierCase(combinedImg,
                                   FFX_RESOURCE_STATE_DEPTH_STENCIL_READ,
                                   VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                                   expectedDepthReadAccess,
                                   expectedDepthReadStages,
                                   VK_IMAGE_ASPECT_DEPTH_BIT,
                                   "combined_depth_stencil_read"));

    // 3. Combined depth/stencil image in writable DEPTH_STENCIL_ATTACHMENT_OPTIMAL.
    UNIT_TEST_CHECK(transitionExternalImage(combinedImg, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL));
    UNIT_TEST_CHECK(runBarrierCase(combinedImg,
                                   FFX_RESOURCE_STATE_DEPTH_ATTACHEMENT,
                                   VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                                   expectedDepthAttachAccess,
                                   expectedDepthAttachStages,
                                   VK_IMAGE_ASPECT_DEPTH_BIT,
                                   "combined_depth_stencil_attachment"));

    // 4. Stencil-only image (when supported by device) uses STENCIL aspect for both barrier and view.
    if (hasStencilOnly)
    {
        UNIT_TEST_CHECK(transitionExternalImage(stencilOnlyImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL));
        UNIT_TEST_CHECK(runBarrierCase(stencilOnlyImg,
                                       FFX_RESOURCE_STATE_DEPTH_STENCIL_READ,
                                       VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                                       expectedDepthReadAccess,
                                       expectedDepthReadStages,
                                       VK_IMAGE_ASPECT_STENCIL_BIT,
                                       "stencil_only_read"));
    }

    // 5. Static bindless texture SRV registration must honor DEPTH_STENCIL_READ layout vs. SHADER_READ_ONLY_OPTIMAL.
    {
        const FfxResourceDescription combinedDesc = ffxGetImageResourceDescriptionVK(combinedImg.image, combinedImg.createInfo, FFX_RESOURCE_USAGE_READ_ONLY);
        FfxResource                  depthReadRes =
            ffxGetResourceVK(reinterpret_cast<void*>(combinedImg.image), combinedDesc, "static_srv_depth_read", FFX_RESOURCE_STATE_DEPTH_STENCIL_READ);
        FfxResource computeReadRes =
            ffxGetResourceVK(reinterpret_cast<void*>(combinedImg.image), combinedDesc, "static_srv_compute_read", FFX_RESOURCE_STATE_COMPUTE_READ);

        ScopedBarrierAndViewRecorder recorderScope;

        FfxStaticResourceDescription staticDesc{};
        staticDesc.resource        = &depthReadRes;
        staticDesc.descriptorType  = FFX_DESCRIPTOR_TEXTURE_SRV;
        staticDesc.descriptorIndex = 0;
        UNIT_TEST_CHECK(backendInterface.fpRegisterStaticResource(&backendInterface, &staticDesc, effectContextId) == FFX_OK);
        UNIT_TEST_CHECK(!gBarrierAndViewRecorder.imageViews.empty());
        UNIT_TEST_CHECK(gBarrierAndViewRecorder.imageViews.back().image == combinedImg.image);
        UNIT_TEST_CHECK(gBarrierAndViewRecorder.imageViews.back().subresourceRange.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT);
        UNIT_TEST_CHECK(!gBarrierAndViewRecorder.updatedSampledImages.empty());
        UNIT_TEST_CHECK(gBarrierAndViewRecorder.updatedSampledImages.back().imageLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);

        staticDesc.resource        = &computeReadRes;
        staticDesc.descriptorIndex = 1;
        UNIT_TEST_CHECK(backendInterface.fpRegisterStaticResource(&backendInterface, &staticDesc, effectContextId) == FFX_OK);
        UNIT_TEST_CHECK(!gBarrierAndViewRecorder.updatedSampledImages.empty());
        UNIT_TEST_CHECK(gBarrierAndViewRecorder.updatedSampledImages.back().imageLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }

    // 6. SDK-created depth target must include VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT so transitioning
    //    it into FFX_RESOURCE_STATE_DEPTH_STENCIL_READ is valid.
    {
        ScopedBarrierAndViewRecorder recorderScope;

        FfxCreateResourceDescription sdkDepthDesc{};
        sdkDepthDesc.heapType                     = FFX_HEAP_TYPE_DEFAULT;
        sdkDepthDesc.resourceDescription.type     = FFX_RESOURCE_TYPE_TEXTURE2D;
        sdkDepthDesc.resourceDescription.format   = ffxGetSurfaceFormatVK(depthOnlyFormat);
        sdkDepthDesc.resourceDescription.width    = depthTestExtent;
        sdkDepthDesc.resourceDescription.height   = depthTestExtent;
        sdkDepthDesc.resourceDescription.depth    = 1;
        sdkDepthDesc.resourceDescription.mipCount = 1;
        sdkDepthDesc.resourceDescription.usage    = FFX_RESOURCE_USAGE_DEPTHTARGET;
        sdkDepthDesc.initialState                 = FFX_RESOURCE_STATE_DEPTH_STENCIL_READ;
        sdkDepthDesc.name                         = "sdk_created_depth_read";
        sdkDepthDesc.initData.type                = FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED;

        FfxResourceInternal sdkDepthRes{};
        UNIT_TEST_CHECK(backendInterface.fpCreateResource(&backendInterface, &sdkDepthDesc, effectContextId, &sdkDepthRes) == FFX_OK);
        UNIT_TEST_CHECK(!gBarrierAndViewRecorder.createdImages.empty());
        UNIT_TEST_CHECK((gBarrierAndViewRecorder.createdImages.back().usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0);

        FfxGpuJobDescription barrierJob{};
        barrierJob.jobType                    = FFX_GPU_JOB_BARRIER;
        barrierJob.barrierDescriptor.resource = sdkDepthRes;
        barrierJob.barrierDescriptor.newState = FFX_RESOURCE_STATE_DEPTH_STENCIL_READ;
        UNIT_TEST_CHECK(backendInterface.fpScheduleGpuJob(&backendInterface, &barrierJob) == FFX_OK);

        VkCommandBuffer cmdBuffer = VK_NULL_HANDLE;
        UNIT_TEST_CHECK(unit_test::vk::BeginCommandBuffer(vkContext, cmdBuffer, &errorMessage));
        UNIT_TEST_CHECK(backendInterface.fpExecuteGpuJobs(&backendInterface, ffxGetCommandListVK(cmdBuffer), effectContextId) == FFX_OK);
        UNIT_TEST_CHECK(unit_test::vk::SubmitCommandBuffer(vkContext, cmdBuffer, &errorMessage));

        bool sawDepthReadBarrier = false;
        for (const VkImageMemoryBarrier2& barrier : gBarrierAndViewRecorder.imageBarriers)
        {
            if (barrier.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL && barrier.dstAccessMask == expectedDepthReadAccess &&
                barrier.subresourceRange.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT)
            {
                sawDepthReadBarrier = true;
            }
        }
        UNIT_TEST_CHECK(sawDepthReadBarrier);

        UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, sdkDepthRes, effectContextId) == FFX_OK);
    }

    // Destroy backend context before external images so dynamic and bindless static image views are released first.
    UNIT_TEST_CHECK(backendInterface.fpDestroyBackendContext(&backendInterface, effectContextId) == FFX_OK);

    destroyExternalImage(stencilOnlyImg);
    destroyExternalImage(combinedImg);
    destroyExternalImage(depthOnlyImg);

    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

UNIT_TEST_CASE(backend_vk, ubo_alignment_uses_min_uniform_buffer_offset_alignment)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    if (!InitVulkanWrapper(MakeDeviceContext(vkContext)))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("Vulkan wrapper initialization unsupported on this Vulkan runtime.");
    }

    constexpr VkDeviceSize kMinUboOffsetAlignment = 256;

    ScopedUboTestHook hookScope;
    gUboTestHook.overrideDeviceProperties        = true;
    gUboTestHook.minUniformBufferOffsetAlignment = kMinUboOffsetAlignment;
    gUboTestHook.nonCoherentAtomSize             = 64;
    gUboTestHook.overrideMemoryAlignment         = 4096;

    FfxInterface         backendInterface{};
    std::vector<uint8_t> scratch;
    UNIT_TEST_CHECK(CreateBackendInterfaceWithMaxContexts(vkContext, backendInterface, scratch, 1));

    uint32_t effectContextId = 0;
    UNIT_TEST_CHECK(backendInterface.fpCreateBackendContext(&backendInterface, FFX_EFFECT_SHAREDAPIBACKEND, nullptr, &effectContextId) == FFX_OK);

    FfxPipelineState computePipeline{};
    UNIT_TEST_CHECK(CreateTestComputePipeline(backendInterface, effectContextId, computePipeline));
    FfxResourceInternal dummyImage{};
    UNIT_TEST_CHECK(CreateDummyImageResource(backendInterface, effectContextId, dummyImage));

    // Descriptor offsets must follow minUniformBufferOffsetAlignment (256B), not VkMemoryRequirements::alignment (4096B).
    const std::vector<std::vector<uint32_t>> payloads{
        std::vector<uint32_t>(28, 1u),  // 112B -> advances 256B
        std::vector<uint32_t>(56, 2u),  // 224B -> advances 256B
        std::vector<uint32_t>(84, 3u),  // 336B -> advances 512B
        std::vector<uint32_t>(28, 4u),  // 112B
    };
    UNIT_TEST_CHECK(ExecuteRecordedComputeBatch(vkContext, backendInterface, effectContextId, computePipeline, dummyImage, payloads) == FFX_OK);
    UNIT_TEST_CHECK(gUboTestHook.updatedUniformBuffers.size() == payloads.size());

    constexpr std::array<VkDeviceSize, 4> kExpectedOffsets{0, 256, 512, 1024};
    for (size_t i = 0; i < payloads.size(); ++i)
    {
        UNIT_TEST_CHECK((gUboTestHook.updatedUniformBuffers[i].offset % kMinUboOffsetAlignment) == 0);
        UNIT_TEST_CHECK(gUboTestHook.updatedUniformBuffers[i].offset == kExpectedOffsets[i]);
    }

    UNIT_TEST_CHECK(backendInterface.fpDestroyPipeline(&backendInterface, &computePipeline, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, dummyImage, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(backendInterface.fpDestroyBackendContext(&backendInterface, effectContextId) == FFX_OK);
    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

UNIT_TEST_CASE(backend_vk, ubo_non_coherent_flush_aligns_to_atom_size)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    if (!InitVulkanWrapper(MakeDeviceContext(vkContext)))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("Vulkan wrapper initialization unsupported on this Vulkan runtime.");
    }

    struct ScopedOverrideReset
    {
        ~ScopedOverrideReset()
        {
            gMemorySelectionOverride.active = false;
        }
    } memoryResetGuard{};

    constexpr VkDeviceSize kMinUboAlign     = 64;
    constexpr VkDeviceSize kNonCoherentAtom = 256;

    // Expose only HOST_VISIBLE (non-coherent) memory types.
    gMemorySelectionOverride.realMemoryProperties                          = vkContext.memoryProperties;
    gMemorySelectionOverride.memoryProperties                              = {};
    gMemorySelectionOverride.memoryProperties.memoryTypeCount              = 1;
    gMemorySelectionOverride.memoryProperties.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    gMemorySelectionOverride.memoryTypeBits                                = 0x1u;
    gMemorySelectionOverride.active                                        = true;

    ScopedUboTestHook hookScope;
    gUboTestHook.overrideDeviceProperties        = true;
    gUboTestHook.minUniformBufferOffsetAlignment = kMinUboAlign;
    gUboTestHook.nonCoherentAtomSize             = kNonCoherentAtom;

    FfxInterface         backendInterface{};
    std::vector<uint8_t> scratch;
    UNIT_TEST_CHECK(CreateBackendInterfaceWithMaxContexts(vkContext, backendInterface, scratch, 1));

    uint32_t           effectContextId = 0;
    const FfxErrorCode createResult    = backendInterface.fpCreateBackendContext(&backendInterface, FFX_EFFECT_SHAREDAPIBACKEND, nullptr, &effectContextId);
    gMemorySelectionOverride.active    = false;
    UNIT_TEST_CHECK(createResult == FFX_OK);

    UNIT_TEST_CHECK(gUboTestHook.mapCallCount == 1);
    UNIT_TEST_CHECK(gUboTestHook.lastMapOffset == 0);
    UNIT_TEST_CHECK(gUboTestHook.lastMapSize == VK_WHOLE_SIZE);

    FfxEffectMemoryUsage vramUsage{};
    UNIT_TEST_CHECK(backendInterface.fpGetBackendGpuMemoryUsage(&backendInterface, &vramUsage) == FFX_OK);
    const VkDeviceSize allocationSize = vramUsage.bufferUsageInBytes;
    UNIT_TEST_CHECK(allocationSize > 0);

    FfxPipelineState computePipeline{};
    UNIT_TEST_CHECK(CreateTestComputePipeline(backendInterface, effectContextId, computePipeline));
    FfxResourceInternal dummyImage{};
    UNIT_TEST_CHECK(CreateDummyImageResource(backendInterface, effectContextId, dummyImage));

    const std::vector<std::vector<uint32_t>> payloads{
        std::vector<uint32_t>(28, 1u),  // 112B
        std::vector<uint32_t>(84, 2u),  // 336B
        std::vector<uint32_t>(28, 3u),  // 112B
    };
    UNIT_TEST_CHECK(ExecuteRecordedComputeBatch(vkContext, backendInterface, effectContextId, computePipeline, dummyImage, payloads) == FFX_OK);
    UNIT_TEST_CHECK(gUboTestHook.updatedUniformBuffers.size() == payloads.size());
    UNIT_TEST_CHECK(!gUboTestHook.flushedRanges.empty());

    std::vector<VkMappedMemoryRange> sortedFlushes = gUboTestHook.flushedRanges;
    std::sort(sortedFlushes.begin(), sortedFlushes.end(), [](const VkMappedMemoryRange& a, const VkMappedMemoryRange& b) { return a.offset < b.offset; });
    for (const VkMappedMemoryRange& range : sortedFlushes)
    {
        UNIT_TEST_CHECK((range.offset % kNonCoherentAtom) == 0);
        UNIT_TEST_CHECK((range.size % kNonCoherentAtom) == 0 || (range.offset + range.size) == allocationSize);
        UNIT_TEST_CHECK(range.size > 0 && (range.offset + range.size) <= allocationSize);
    }

    for (size_t i = 0; i < gUboTestHook.updatedUniformBuffers.size(); ++i)
    {
        const VkDescriptorBufferInfo& desc       = gUboTestHook.updatedUniformBuffers[i];
        VkDeviceSize                  coveredEnd = desc.offset;
        for (const VkMappedMemoryRange& range : sortedFlushes)
        {
            if (range.offset <= coveredEnd && (range.offset + range.size) > coveredEnd)
            {
                coveredEnd = range.offset + range.size;
            }
        }
        UNIT_TEST_CHECK(coveredEnd >= (desc.offset + desc.range));
        UNIT_TEST_CHECK((desc.offset % kNonCoherentAtom) == 0);
        if (i > 0)
        {
            const VkDescriptorBufferInfo& prev        = gUboTestHook.updatedUniformBuffers[i - 1];
            const VkDeviceSize            prevAtomEnd = ((prev.offset + prev.range + kNonCoherentAtom - 1) / kNonCoherentAtom) * kNonCoherentAtom;
            UNIT_TEST_CHECK(prevAtomEnd <= desc.offset);
        }
    }

    UNIT_TEST_CHECK(backendInterface.fpDestroyPipeline(&backendInterface, &computePipeline, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(backendInterface.fpDestroyResource(&backendInterface, dummyImage, effectContextId) == FFX_OK);
    UNIT_TEST_CHECK(backendInterface.fpDestroyBackendContext(&backendInterface, effectContextId) == FFX_OK);
    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

UNIT_TEST_CASE(backend_vk, register_custom_constant_buffer_allocator_is_per_context)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    if (!InitVulkanWrapper(MakeDeviceContext(vkContext)))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("Vulkan wrapper initialization unsupported on this Vulkan runtime.");
    }

    static unit_test::vk::Buffer sCustomBuffer{};
    static uint32_t              sCustomCallCount = 0;
    static VkDeviceSize          sCustomOffset    = 512;
    sCustomCallCount                              = 0;

    UNIT_TEST_CHECK(unit_test::vk::CreateBuffer(vkContext,
                                                4096,
                                                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                                sCustomBuffer,
                                                &errorMessage));

    const auto customAllocator = [](void* data, const FfxUInt64 dataSize) -> FfxConstantAllocation {
        (void)data;
        (void)dataSize;
        ++sCustomCallCount;
        FfxConstantAllocation alloc{};
        alloc.resource.resource = sCustomBuffer.buffer;
        alloc.handle            = sCustomOffset;
        return alloc;
    };

    ScopedUboTestHook hookScope;

    FfxInterface         interfaceA{};
    FfxInterface         interfaceB{};
    std::vector<uint8_t> scratchA;
    std::vector<uint8_t> scratchB;
    UNIT_TEST_CHECK(CreateBackendInterfaceWithMaxContexts(vkContext, interfaceA, scratchA, 1));
    UNIT_TEST_CHECK(CreateBackendInterfaceWithMaxContexts(vkContext, interfaceB, scratchB, 1));
    UNIT_TEST_CHECK(interfaceA.fpRegisterConstantBufferAllocator != nullptr);
    UNIT_TEST_CHECK(interfaceB.fpRegisterConstantBufferAllocator != nullptr);

    // Register on Context A before CreateBackendContext to verify resetBackendContext preserves it.
    interfaceA.fpRegisterConstantBufferAllocator(&interfaceA, customAllocator);

    uint32_t contextIdA = 0;
    uint32_t contextIdB = 0;
    UNIT_TEST_CHECK(interfaceA.fpCreateBackendContext(&interfaceA, FFX_EFFECT_SHAREDAPIBACKEND, nullptr, &contextIdA) == FFX_OK);
    UNIT_TEST_CHECK(interfaceB.fpCreateBackendContext(&interfaceB, FFX_EFFECT_SHAREDAPIBACKEND, nullptr, &contextIdB) == FFX_OK);

    FfxPipelineState pipelineA{};
    FfxPipelineState pipelineB{};
    UNIT_TEST_CHECK(CreateTestComputePipeline(interfaceA, contextIdA, pipelineA));
    UNIT_TEST_CHECK(CreateTestComputePipeline(interfaceB, contextIdB, pipelineB));
    FfxResourceInternal dummyA{};
    FfxResourceInternal dummyB{};
    UNIT_TEST_CHECK(CreateDummyImageResource(interfaceA, contextIdA, dummyA));
    UNIT_TEST_CHECK(CreateDummyImageResource(interfaceB, contextIdB, dummyB));

    const std::vector<std::vector<uint32_t>> singlePayload{std::vector<uint32_t>(16, 42u)};

    // Context A uses the custom allocator.
    UNIT_TEST_CHECK(ExecuteRecordedComputeBatch(vkContext, interfaceA, contextIdA, pipelineA, dummyA, singlePayload) == FFX_OK);
    UNIT_TEST_CHECK(sCustomCallCount == 1);
    UNIT_TEST_CHECK(gUboTestHook.updatedUniformBuffers.size() == 1);
    UNIT_TEST_CHECK(gUboTestHook.updatedUniformBuffers[0].buffer == sCustomBuffer.buffer);
    UNIT_TEST_CHECK(gUboTestHook.updatedUniformBuffers[0].offset == sCustomOffset);

    // Context B remains unaffected and uses its own internal fallback UBO.
    UNIT_TEST_CHECK(ExecuteRecordedComputeBatch(vkContext, interfaceB, contextIdB, pipelineB, dummyB, singlePayload) == FFX_OK);
    UNIT_TEST_CHECK(sCustomCallCount == 1);
    UNIT_TEST_CHECK(gUboTestHook.updatedUniformBuffers.size() == 2);
    UNIT_TEST_CHECK(gUboTestHook.updatedUniformBuffers[1].buffer != sCustomBuffer.buffer);

    // Unregistering Context A restores its internal fallback UBO.
    interfaceA.fpRegisterConstantBufferAllocator(&interfaceA, nullptr);
    UNIT_TEST_CHECK(ExecuteRecordedComputeBatch(vkContext, interfaceA, contextIdA, pipelineA, dummyA, singlePayload) == FFX_OK);
    UNIT_TEST_CHECK(sCustomCallCount == 1);
    UNIT_TEST_CHECK(gUboTestHook.updatedUniformBuffers.size() == 3);
    UNIT_TEST_CHECK(gUboTestHook.updatedUniformBuffers[2].buffer != sCustomBuffer.buffer);

    UNIT_TEST_CHECK(interfaceB.fpDestroyPipeline(&interfaceB, &pipelineB, contextIdB) == FFX_OK);
    UNIT_TEST_CHECK(interfaceB.fpDestroyResource(&interfaceB, dummyB, contextIdB) == FFX_OK);
    UNIT_TEST_CHECK(interfaceB.fpDestroyBackendContext(&interfaceB, contextIdB) == FFX_OK);

    UNIT_TEST_CHECK(interfaceA.fpDestroyPipeline(&interfaceA, &pipelineA, contextIdA) == FFX_OK);
    UNIT_TEST_CHECK(interfaceA.fpDestroyResource(&interfaceA, dummyA, contextIdA) == FFX_OK);
    UNIT_TEST_CHECK(interfaceA.fpDestroyBackendContext(&interfaceA, contextIdA) == FFX_OK);

    unit_test::vk::DestroyBuffer(vkContext, sCustomBuffer);
    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization): unit_test AutoRegister macro
UNIT_TEST_CASE(backend_vk, physical_device_capabilities_contracts)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL("Vulkan unavailable: " + errorMessage);
    }

    const VkPhysicalDeviceContext validCtx{
        vkContext.physicalDevice,
        vkContext.instance,
        vkContext.getInstanceProcAddr,
        0u,
    };
    FfxPhysicalDeviceCapabilities caps{};

    UNIT_TEST_CHECK(ffxGetPhysicalDeviceCapabilitiesVK(&validCtx, nullptr) == FFX_ERROR_INVALID_POINTER);
    UNIT_TEST_CHECK(ffxGetPhysicalDeviceCapabilitiesVK(nullptr, &caps) == FFX_ERROR_INVALID_ARGUMENT);

    VkPhysicalDeviceContext badCtx = validCtx;
    badCtx.vkInstance              = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(ffxGetPhysicalDeviceCapabilitiesVK(&badCtx, &caps) == FFX_ERROR_INVALID_ARGUMENT);
    badCtx                  = validCtx;
    badCtx.vkPhysicalDevice = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(ffxGetPhysicalDeviceCapabilitiesVK(&badCtx, &caps) == FFX_ERROR_INVALID_ARGUMENT);
    badCtx                       = validCtx;
    badCtx.vkGetInstanceProcAddr = nullptr;
    UNIT_TEST_CHECK(ffxGetPhysicalDeviceCapabilitiesVK(&badCtx, &caps) == FFX_ERROR_INVALID_ARGUMENT);

    const FfxErrorCode probeErr = ffxGetPhysicalDeviceCapabilitiesVK(&validCtx, &caps);
    unit_test::vk::DestroyVulkanContext(vkContext);

    UNIT_TEST_CHECK(probeErr == FFX_OK);
    return true;
}
