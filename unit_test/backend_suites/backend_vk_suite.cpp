/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "../framework/test_framework.h"
#include "../framework/vk_test_utils.h"

#include <FidelityFX/host/backends/vk/vk_wrapper.h>
#include <ffx_api/vk/ffx_api_vk.h>
#include "../../layer/LayerPropertyEnumeration.h"

#include <array>
#include <cstring>
#include <string>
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
        if (pName != nullptr && std::strcmp(pName, "vkGetPhysicalDeviceMemoryProperties") == 0)
        {
            return reinterpret_cast<PFN_vkVoidFunction>(&InterceptGetPhysicalDeviceMemoryProperties);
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
            if (std::strcmp(pName, "vkCmdCopyImage") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptCmdCopyImage);
            }
            if (std::strcmp(pName, "vkCmdCopyBufferToImage") == 0)
            {
                return reinterpret_cast<PFN_vkVoidFunction>(&InterceptCmdCopyBufferToImage);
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
        gCopyCommandRecorder.realCmdCopyImage       = reinterpret_cast<PFN_vkCmdCopyImage>(vkContext.getDeviceProcAddr(vkContext.device, "vkCmdCopyImage"));
        gCopyCommandRecorder.realCmdCopyBufferToImage =
            reinterpret_cast<PFN_vkCmdCopyBufferToImage>(vkContext.getDeviceProcAddr(vkContext.device, "vkCmdCopyBufferToImage"));

        VkDeviceContext deviceContext{};
        deviceContext.vkDevice              = vkContext.device;
        deviceContext.vkPhysicalDevice      = vkContext.physicalDevice;
        deviceContext.vkInstance            = vkContext.instance;
        deviceContext.vkDeviceProcAddr      = &InterceptGetDeviceProcAddr;
        deviceContext.vkGetInstanceProcAddr = &InterceptGetInstanceProcAddr;
        return deviceContext;
    }

    bool CreateBackendInterface(unit_test::vk::VulkanContext& vkContext, FfxInterface& outInterface, std::vector<uint8_t>& scratch)
    {
        VkDeviceContext deviceContext = MakeDeviceContext(vkContext);

        const size_t scratchSize = ffxGetScratchMemorySizeVK(deviceContext, 8);
        UNIT_TEST_CHECK(scratchSize > 0);
        scratch.resize(scratchSize);

        const FfxDevice device = ffxGetDeviceVK(&deviceContext);
        UNIT_TEST_CHECK(device != nullptr);
        UNIT_TEST_CHECK(ffxGetInterfaceVK(&outInterface, device, scratch.data(), scratch.size(), 8) == FFX_OK);
        return true;
    }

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
    UNIT_TEST_CHECK(unit_test::vk::ReadbackRgba8Image(vkContext, readbackImage, readbackPixels, &errorMessage));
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
