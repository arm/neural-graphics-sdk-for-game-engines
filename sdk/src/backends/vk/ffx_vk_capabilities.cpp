/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include <FidelityFX/host/backends/vk/ffx_vk.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <new>

namespace
{
    constexpr uint32_t kMaxEnumerationAttempts = 4u;

    template <typename ProcType>
    bool ResolveInstanceProc(PFN_vkGetInstanceProcAddr getInstanceProcAddr, VkInstance instance, ProcType& outProc, const char* name) noexcept
    {
        outProc = reinterpret_cast<ProcType>(getInstanceProcAddr(instance, name));
        return outProc != nullptr;
    }

    template <typename ProcType>
    bool ResolveInstanceProcWithKhrFallback(PFN_vkGetInstanceProcAddr getInstanceProcAddr,
                                            VkInstance                instance,
                                            ProcType&                 outProc,
                                            const char*               coreName) noexcept
    {
        if (ResolveInstanceProc(getInstanceProcAddr, instance, outProc, coreName))
        {
            return true;
        }
        char      khrName[64]{};
        const int written = std::snprintf(khrName, sizeof(khrName), "%sKHR", coreName);
        if (written <= 0 || static_cast<std::size_t>(written) >= sizeof(khrName))
        {
            outProc = nullptr;
            return false;
        }
        return ResolveInstanceProc(getInstanceProcAddr, instance, outProc, khrName);
    }

    FfxErrorCode MapVulkanQueryError(VkResult result) noexcept
    {
        return (result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY) ? FFX_ERROR_OUT_OF_MEMORY : FFX_ERROR_BACKEND_API_ERROR;
    }

    template <typename T, typename EnumerateFn, typename InitElemFn>
    FfxErrorCode EnumerateVulkanArray(EnumerateFn enumerateFn, InitElemFn initElemFn, std::unique_ptr<T[]>& outItems, uint32_t& outCount) noexcept
    {
        outItems.reset();
        outCount = 0u;

        for (uint32_t attempt = 0u; attempt < kMaxEnumerationAttempts; ++attempt)
        {
            uint32_t       count    = 0u;
            const VkResult countRes = enumerateFn(&count, nullptr);
            if (countRes != VK_SUCCESS)
            {
                return MapVulkanQueryError(countRes);
            }
            if (count == 0u)
            {
                return FFX_OK;
            }
            if (count > std::numeric_limits<std::size_t>::max() / sizeof(T))
            {
                return FFX_ERROR_OUT_OF_MEMORY;
            }

            std::unique_ptr<T[]> buffer(new (std::nothrow) T[count]());
            if (!buffer)
            {
                return FFX_ERROR_OUT_OF_MEMORY;
            }
            for (uint32_t i = 0u; i < count; ++i)
            {
                initElemFn(buffer[i]);
            }

            uint32_t       written = count;
            const VkResult fillRes = enumerateFn(&written, buffer.get());
            if (fillRes == VK_SUCCESS && written <= count)
            {
                outItems = std::move(buffer);
                outCount = written;
                return FFX_OK;
            }
            if (fillRes != VK_INCOMPLETE)
            {
                return MapVulkanQueryError(fillRes);
            }
        }

        return FFX_ERROR_BACKEND_API_ERROR;
    }

    template <typename T>
    void AppendOutStruct(void**& tail, T& nextStruct) noexcept
    {
        nextStruct.pNext = nullptr;
        *tail            = &nextStruct;
        tail             = &nextStruct.pNext;
    }

    void CopyOpticalFlowProperties(const VkQueueFamilyDataGraphOpticalFlowPropertiesARM& src, FfxPhysicalDeviceCapabilities& dst) noexcept
    {
        dst.opticalFlowCostSupported = src.costSupported == VK_TRUE;
        dst.opticalFlowHintSupported = src.hintSupported == VK_TRUE;
        dst.supportedHintGridSizes   = static_cast<uint32_t>(src.supportedHintGridSizes);
        dst.supportedOutputGridSizes = static_cast<uint32_t>(src.supportedOutputGridSizes);
        dst.dataGraphOFMinWidth      = src.minWidth;
        dst.dataGraphOFMinHeight     = src.minHeight;
        dst.dataGraphOFMaxWidth      = src.maxWidth;
        dst.dataGraphOFMaxHeight     = src.maxHeight;
    }
}  // namespace

FFX_API FfxErrorCode ffxGetPhysicalDeviceCapabilitiesVK(const VkPhysicalDeviceContext* vkPhysicalDeviceContext, FfxPhysicalDeviceCapabilities* outCapabilities)
{
    if (!outCapabilities)
    {
        return FFX_ERROR_INVALID_POINTER;
    }
    *outCapabilities = {};

    if (!vkPhysicalDeviceContext || vkPhysicalDeviceContext->vkInstance == VK_NULL_HANDLE || vkPhysicalDeviceContext->vkPhysicalDevice == VK_NULL_HANDLE ||
        vkPhysicalDeviceContext->vkGetInstanceProcAddr == nullptr)
    {
        return FFX_ERROR_INVALID_ARGUMENT;
    }

    const VkInstance                instance            = vkPhysicalDeviceContext->vkInstance;
    const VkPhysicalDevice          physicalDevice      = vkPhysicalDeviceContext->vkPhysicalDevice;
    const PFN_vkGetInstanceProcAddr getInstanceProcAddr = vkPhysicalDeviceContext->vkGetInstanceProcAddr;

    PFN_vkGetPhysicalDeviceProperties            getPhysicalDeviceProperties  = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties     enumerateDeviceExtensions    = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties      getPhysicalDeviceFormatProps = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties getQueueFamilyProperties     = nullptr;

    if (!ResolveInstanceProc(getInstanceProcAddr, instance, getPhysicalDeviceProperties, "vkGetPhysicalDeviceProperties") ||
        !ResolveInstanceProc(getInstanceProcAddr, instance, enumerateDeviceExtensions, "vkEnumerateDeviceExtensionProperties") ||
        !ResolveInstanceProc(getInstanceProcAddr, instance, getPhysicalDeviceFormatProps, "vkGetPhysicalDeviceFormatProperties") ||
        !ResolveInstanceProc(getInstanceProcAddr, instance, getQueueFamilyProperties, "vkGetPhysicalDeviceQueueFamilyProperties"))
    {
        return FFX_ERROR_BACKEND_API_ERROR;
    }

    VkPhysicalDeviceProperties physicalProps{};
    getPhysicalDeviceProperties(physicalDevice, &physicalProps);
    outCapabilities->vendorId = physicalProps.vendorID;

    const uint32_t deviceApiVersion    = physicalProps.apiVersion;
    const uint32_t requestedApiVersion = vkPhysicalDeviceContext->instanceApiVersion;
    const uint32_t effectiveApiVersion = (requestedApiVersion != 0u) ? std::min(requestedApiVersion, deviceApiVersion) : deviceApiVersion;
    const bool     isStandardVariant =
        (VK_API_VERSION_VARIANT(deviceApiVersion) == 0u) && (requestedApiVersion == 0u || VK_API_VERSION_VARIANT(requestedApiVersion) == 0u);

    if (!isStandardVariant || deviceApiVersion < VK_API_VERSION_1_3 || effectiveApiVersion < VK_API_VERSION_1_1)
    {
        return FFX_OK;
    }

    PFN_vkGetPhysicalDeviceFeatures2   getPhysicalDeviceFeatures2   = nullptr;
    PFN_vkGetPhysicalDeviceProperties2 getPhysicalDeviceProperties2 = nullptr;
    if (!ResolveInstanceProcWithKhrFallback(getInstanceProcAddr, instance, getPhysicalDeviceFeatures2, "vkGetPhysicalDeviceFeatures2") ||
        !ResolveInstanceProcWithKhrFallback(getInstanceProcAddr, instance, getPhysicalDeviceProperties2, "vkGetPhysicalDeviceProperties2"))
    {
        return FFX_ERROR_BACKEND_API_ERROR;
    }

    outCapabilities->apiVersionSupported = true;

    std::unique_ptr<VkExtensionProperties[]> extensions;
    uint32_t                                 extensionCount = 0u;
    const FfxErrorCode                       extErr =
        EnumerateVulkanArray([&](uint32_t* count, VkExtensionProperties* values) { return enumerateDeviceExtensions(physicalDevice, nullptr, count, values); },
                             [](VkExtensionProperties&) {},
                             extensions,
                             extensionCount);
    if (extErr != FFX_OK)
    {
        return extErr;
    }

    bool has8BitStorageExt          = false;
    bool hasFloat16Int8Ext          = false;
    bool hasVulkanMemoryModelExt    = false;
    bool hasSync2Ext                = false;
    bool hasArmTensorsExt           = false;
    bool hasArmDataGraphExt         = false;
    bool hasArmOpticalFlowExt       = false;
    bool hasReplicatedCompositesExt = false;
    bool hasDeferredHostOpsExt      = false;

    for (uint32_t i = 0u; i < extensionCount; ++i)
    {
        const char* extName = extensions[i].extensionName;
        if (std::strcmp(extName, VK_ARM_TENSORS_EXTENSION_NAME) == 0)
        {
            hasArmTensorsExt = true;
        }
        else if (std::strcmp(extName, VK_ARM_DATA_GRAPH_EXTENSION_NAME) == 0)
        {
            hasArmDataGraphExt = true;
        }
        else if (std::strcmp(extName, VK_ARM_DATA_GRAPH_OPTICAL_FLOW_EXTENSION_NAME) == 0)
        {
            hasArmOpticalFlowExt = true;
        }
        else if (std::strcmp(extName, VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME) == 0)
        {
            hasReplicatedCompositesExt = true;
        }
        else if (std::strcmp(extName, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME) == 0)
        {
            hasDeferredHostOpsExt = true;
        }
        else if (std::strcmp(extName, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME) == 0)
        {
            hasSync2Ext = true;
        }
        else if (std::strcmp(extName, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME) == 0)
        {
            hasFloat16Int8Ext = true;
        }
        else if (std::strcmp(extName, VK_KHR_8BIT_STORAGE_EXTENSION_NAME) == 0)
        {
            has8BitStorageExt = true;
        }
        else if (std::strcmp(extName, VK_KHR_VULKAN_MEMORY_MODEL_EXTENSION_NAME) == 0)
        {
            hasVulkanMemoryModelExt = true;
        }
    }

    VkPhysicalDeviceFeatures2 features2{};
    features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    void** tail     = &features2.pNext;

    VkPhysicalDeviceVulkan11Features vulkan11{};
    vulkan11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    VkPhysicalDeviceVulkan12Features vulkan12{};
    vulkan12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    VkPhysicalDeviceVulkan13Features vulkan13{};
    vulkan13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;

    VkPhysicalDevice16BitStorageFeatures storage16Features{};
    storage16Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES;
    VkPhysicalDevice8BitStorageFeatures storage8Features{};
    storage8Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES;
    VkPhysicalDeviceShaderFloat16Int8Features float16Int8Features{};
    float16Int8Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES;
    VkPhysicalDeviceVulkanMemoryModelFeatures memoryModelFeatures{};
    memoryModelFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES;
    VkPhysicalDeviceSynchronization2FeaturesKHR sync2Features{};
    sync2Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR;

    VkPhysicalDeviceTensorFeaturesARM tensorFeatures{};
    tensorFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TENSOR_FEATURES_ARM;
    VkPhysicalDeviceDataGraphFeaturesARM dataGraphFeatures{};
    dataGraphFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DATA_GRAPH_FEATURES_ARM;
    VkPhysicalDeviceDataGraphOpticalFlowFeaturesARM opticalFlowFeatures{};
    opticalFlowFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DATA_GRAPH_OPTICAL_FLOW_FEATURES_ARM;
    VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT replicatedCompositesFeatures{};
    replicatedCompositesFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_REPLICATED_COMPOSITES_FEATURES_EXT;

    const bool useVulkan12Structs = effectiveApiVersion >= VK_API_VERSION_1_2;
    const bool useVulkan13Structs = effectiveApiVersion >= VK_API_VERSION_1_3;

    if (useVulkan12Structs)
    {
        AppendOutStruct(tail, vulkan11);
        AppendOutStruct(tail, vulkan12);
    }
    else
    {
        AppendOutStruct(tail, storage16Features);
        if (has8BitStorageExt)
        {
            AppendOutStruct(tail, storage8Features);
        }
        if (hasFloat16Int8Ext)
        {
            AppendOutStruct(tail, float16Int8Features);
        }
        if (hasVulkanMemoryModelExt)
        {
            AppendOutStruct(tail, memoryModelFeatures);
        }
    }

    if (useVulkan13Structs)
    {
        AppendOutStruct(tail, vulkan13);
    }
    else if (hasSync2Ext)
    {
        AppendOutStruct(tail, sync2Features);
    }

    if (hasArmTensorsExt)
    {
        AppendOutStruct(tail, tensorFeatures);
    }
    if (hasArmDataGraphExt)
    {
        AppendOutStruct(tail, dataGraphFeatures);
    }
    if (hasArmOpticalFlowExt)
    {
        AppendOutStruct(tail, opticalFlowFeatures);
    }
    if (hasReplicatedCompositesExt)
    {
        AppendOutStruct(tail, replicatedCompositesFeatures);
    }

    getPhysicalDeviceFeatures2(physicalDevice, &features2);

    outCapabilities->fragmentStoresAndAtomicsSupported    = features2.features.fragmentStoresAndAtomics == VK_TRUE;
    outCapabilities->extendedStorageImageFormatsSupported = features2.features.shaderStorageImageExtendedFormats == VK_TRUE;

    VkFormatProperties r11g11b10Props{};
    getPhysicalDeviceFormatProps(physicalDevice, VK_FORMAT_B10G11R11_UFLOAT_PACK32, &r11g11b10Props);
    outCapabilities->r11g11b10StorageImageSupported =
        outCapabilities->extendedStorageImageFormatsSupported &&
        ((r11g11b10Props.optimalTilingFeatures & static_cast<VkFormatFeatureFlags>(VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) != 0u);

    bool shaderFloat16                = false;
    bool storageBuffer16Bit           = false;
    bool uniformAndStorageBuffer16Bit = false;
    if (useVulkan12Structs)
    {
        storageBuffer16Bit                                = vulkan11.storageBuffer16BitAccess == VK_TRUE;
        uniformAndStorageBuffer16Bit                      = vulkan11.uniformAndStorageBuffer16BitAccess == VK_TRUE;
        shaderFloat16                                     = vulkan12.shaderFloat16 == VK_TRUE;
        outCapabilities->shaderInt8Supported              = vulkan12.shaderInt8 == VK_TRUE;
        outCapabilities->storageBuffer8BitAccessSupported = vulkan12.storageBuffer8BitAccess == VK_TRUE;
        outCapabilities->vulkanMemoryModelSupported       = (vulkan12.vulkanMemoryModel == VK_TRUE) && (vulkan12.vulkanMemoryModelDeviceScope == VK_TRUE);
    }
    else
    {
        storageBuffer16Bit                                = storage16Features.storageBuffer16BitAccess == VK_TRUE;
        uniformAndStorageBuffer16Bit                      = storage16Features.uniformAndStorageBuffer16BitAccess == VK_TRUE;
        shaderFloat16                                     = float16Int8Features.shaderFloat16 == VK_TRUE;
        outCapabilities->shaderInt8Supported              = float16Int8Features.shaderInt8 == VK_TRUE;
        outCapabilities->storageBuffer8BitAccessSupported = storage8Features.storageBuffer8BitAccess == VK_TRUE;
        outCapabilities->vulkanMemoryModelSupported =
            (memoryModelFeatures.vulkanMemoryModel == VK_TRUE) && (memoryModelFeatures.vulkanMemoryModelDeviceScope == VK_TRUE);
    }

    outCapabilities->fp16Supported        = shaderFloat16 && storageBuffer16Bit && uniformAndStorageBuffer16Bit;
    outCapabilities->shaderInt16Supported = features2.features.shaderInt16 == VK_TRUE;
    outCapabilities->extendedSynchronizationSupported =
        useVulkan13Structs ? (vulkan13.synchronization2 == VK_TRUE) : (hasSync2Ext && sync2Features.synchronization2 == VK_TRUE);

    outCapabilities->tensorSupported = hasArmTensorsExt && (tensorFeatures.tensors == VK_TRUE);
    const bool shaderTensorAccess    = outCapabilities->tensorSupported && (tensorFeatures.shaderTensorAccess == VK_TRUE);
    outCapabilities->dataGraphSupported =
        hasArmDataGraphExt && (dataGraphFeatures.dataGraph == VK_TRUE) && (dataGraphFeatures.dataGraphShaderModule == VK_TRUE);
    outCapabilities->dataGraphOFSupported                = hasArmOpticalFlowExt && (opticalFlowFeatures.dataGraphOpticalFlow == VK_TRUE);
    outCapabilities->shaderReplicatedCompositesSupported = hasReplicatedCompositesExt && (replicatedCompositesFeatures.shaderReplicatedComposites == VK_TRUE);
    outCapabilities->deferredHostOperationsSupported     = hasDeferredHostOpsExt;

    if (shaderTensorAccess)
    {
        VkPhysicalDeviceTensorPropertiesARM tensorProps{};
        tensorProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TENSOR_PROPERTIES_ARM;

        VkPhysicalDeviceProperties2 props2{};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &tensorProps;
        getPhysicalDeviceProperties2(physicalDevice, &props2);

        outCapabilities->fragmentSupportTensor =
            (tensorProps.shaderTensorSupportedStages & static_cast<VkShaderStageFlags>(VK_SHADER_STAGE_FRAGMENT_BIT)) != 0u;
        outCapabilities->computeSupportTensor = (tensorProps.shaderTensorSupportedStages & static_cast<VkShaderStageFlags>(VK_SHADER_STAGE_COMPUTE_BIT)) != 0u;
    }

    if (!outCapabilities->dataGraphSupported)
    {
        return FFX_OK;
    }

    // Resolve VK_ARM_data_graph* physical-device commands strictly when advertised on this VkPhysicalDevice
    // to prevent calling loader trampolines on GPUs without the extension.
    PFN_vkGetPhysicalDeviceQueueFamilyDataGraphPropertiesARM queryQueueDataGraphProps = nullptr;
    if (!ResolveInstanceProc(getInstanceProcAddr, instance, queryQueueDataGraphProps, "vkGetPhysicalDeviceQueueFamilyDataGraphPropertiesARM"))
    {
        return FFX_ERROR_BACKEND_API_ERROR;
    }

    PFN_vkGetPhysicalDeviceQueueFamilyDataGraphEngineOperationPropertiesARM queryQueueDataGraphOpProps = nullptr;
    if (outCapabilities->dataGraphOFSupported &&
        !ResolveInstanceProc(getInstanceProcAddr, instance, queryQueueDataGraphOpProps, "vkGetPhysicalDeviceQueueFamilyDataGraphEngineOperationPropertiesARM"))
    {
        // Older optical-flow drafts advertise the extension without this entry point; mark OF unsupported so NSS is unaffected.
        outCapabilities->dataGraphOFSupported = false;
    }

    uint32_t queueFamilyCount = 0u;
    getQueueFamilyProperties(physicalDevice, &queueFamilyCount, nullptr);
    if (queueFamilyCount == 0u)
    {
        return FFX_OK;
    }
    if (queueFamilyCount > std::numeric_limits<std::size_t>::max() / sizeof(VkQueueFamilyProperties))
    {
        return FFX_ERROR_OUT_OF_MEMORY;
    }
    std::unique_ptr<VkQueueFamilyProperties[]> queueFamilies(new (std::nothrow) VkQueueFamilyProperties[queueFamilyCount]());
    if (!queueFamilies)
    {
        return FFX_ERROR_OUT_OF_MEMORY;
    }
    getQueueFamilyProperties(physicalDevice, &queueFamilyCount, queueFamilies.get());

    constexpr VkQueueFlags kDataGraphBit        = static_cast<VkQueueFlags>(VK_QUEUE_DATA_GRAPH_BIT_ARM);
    constexpr VkQueueFlags kGraphicsComputeMask = static_cast<VkQueueFlags>(VK_QUEUE_GRAPHICS_BIT) | static_cast<VkQueueFlags>(VK_QUEUE_COMPUTE_BIT);
    constexpr VkDataGraphOpticalFlowGridSizeFlagsARM kCompatibleOfGrids =
        static_cast<VkDataGraphOpticalFlowGridSizeFlagsARM>(VK_DATA_GRAPH_OPTICAL_FLOW_GRID_SIZE_1X1_BIT_ARM) |
        static_cast<VkDataGraphOpticalFlowGridSizeFlagsARM>(VK_DATA_GRAPH_OPTICAL_FLOW_GRID_SIZE_2X2_BIT_ARM) |
        static_cast<VkDataGraphOpticalFlowGridSizeFlagsARM>(VK_DATA_GRAPH_OPTICAL_FLOW_GRID_SIZE_4X4_BIT_ARM) |
        static_cast<VkDataGraphOpticalFlowGridSizeFlagsARM>(VK_DATA_GRAPH_OPTICAL_FLOW_GRID_SIZE_8X8_BIT_ARM);

    for (uint32_t familyIndex = 0u; familyIndex < queueFamilyCount; ++familyIndex)
    {
        const VkQueueFamilyProperties& family = queueFamilies[familyIndex];
        if (family.queueCount == 0u || (family.queueFlags & kDataGraphBit) == 0u)
        {
            continue;
        }

        const bool hasGraphicsAndCompute = (family.queueFlags & kGraphicsComputeMask) == kGraphicsComputeMask;

        std::unique_ptr<VkQueueFamilyDataGraphPropertiesARM[]> dgOperations;
        uint32_t                                               opCount = 0u;
        const FfxErrorCode                                     opErr   = EnumerateVulkanArray(
            [&](uint32_t* count, VkQueueFamilyDataGraphPropertiesARM* values) { return queryQueueDataGraphProps(physicalDevice, familyIndex, count, values); },
            [](VkQueueFamilyDataGraphPropertiesARM& elem) { elem.sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_DATA_GRAPH_PROPERTIES_ARM; },
            dgOperations,
            opCount);
        if (opErr != FFX_OK)
        {
            return opErr;
        }
        if (opCount == 0u)
        {
            continue;
        }

        bool familySupportsTosa = false;
        for (uint32_t k = 0u; k < opCount; ++k)
        {
            const VkQueueFamilyDataGraphPropertiesARM& op = dgOperations[k];
            if (op.engine.type == VK_PHYSICAL_DEVICE_DATA_GRAPH_PROCESSING_ENGINE_TYPE_DEFAULT_ARM && op.engine.isForeign == VK_FALSE &&
                op.operation.operationType == VK_PHYSICAL_DEVICE_DATA_GRAPH_OPERATION_TYPE_SPIRV_EXTENDED_INSTRUCTION_SET_ARM)
            {
                familySupportsTosa = true;
                break;
            }
        }

        const bool familyViableForNeural = hasGraphicsAndCompute && familySupportsTosa;
        if (familyViableForNeural)
        {
            outCapabilities->dataGraphQueueSupported = true;
        }

        if (queryQueueDataGraphOpProps == nullptr || outCapabilities->opticalFlowQueueSupported)
        {
            continue;
        }

        VkQueueFamilyDataGraphOpticalFlowPropertiesARM mergedOfProps{};
        bool                                           foundCompatibleOf = false;
        for (uint32_t k = 0u; k < opCount; ++k)
        {
            const VkQueueFamilyDataGraphPropertiesARM& op = dgOperations[k];
            if (op.engine.type != VK_PHYSICAL_DEVICE_DATA_GRAPH_PROCESSING_ENGINE_TYPE_DEFAULT_ARM || op.engine.isForeign != VK_FALSE ||
                op.operation.operationType != VK_PHYSICAL_DEVICE_DATA_GRAPH_OPERATION_TYPE_OPTICAL_FLOW_ARM ||
                std::strncmp(op.operation.name, "OpticalFlow", sizeof(op.operation.name)) != 0)
            {
                continue;
            }

            VkQueueFamilyDataGraphOpticalFlowPropertiesARM ofProps{};
            ofProps.sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_DATA_GRAPH_OPTICAL_FLOW_PROPERTIES_ARM;
            // vkGetPhysicalDeviceQueueFamilyDataGraphEngineOperationPropertiesARM takes sType-tagged VkBaseOutStructure*.
            const VkResult ofRes = queryQueueDataGraphOpProps(physicalDevice, familyIndex, &op, reinterpret_cast<VkBaseOutStructure*>(&ofProps));
            if (ofRes == VK_ERROR_OUT_OF_HOST_MEMORY || ofRes == VK_ERROR_OUT_OF_DEVICE_MEMORY)
            {
                return FFX_ERROR_OUT_OF_MEMORY;
            }
            if (ofRes != VK_SUCCESS || (ofProps.supportedOutputGridSizes & kCompatibleOfGrids) == 0u || ofProps.maxWidth == 0u || ofProps.maxHeight == 0u ||
                ofProps.minWidth > ofProps.maxWidth || ofProps.minHeight > ofProps.maxHeight)
            {
                continue;
            }

            if (!foundCompatibleOf)
            {
                mergedOfProps     = ofProps;
                foundCompatibleOf = true;
            }
            else
            {
                mergedOfProps.supportedOutputGridSizes |= ofProps.supportedOutputGridSizes;
                mergedOfProps.supportedHintGridSizes |= ofProps.supportedHintGridSizes;
                mergedOfProps.costSupported = (mergedOfProps.costSupported == VK_TRUE || ofProps.costSupported == VK_TRUE) ? VK_TRUE : VK_FALSE;
                mergedOfProps.hintSupported = (mergedOfProps.hintSupported == VK_TRUE || ofProps.hintSupported == VK_TRUE) ? VK_TRUE : VK_FALSE;
            }
        }

        if (foundCompatibleOf)
        {
            if (outCapabilities->supportedOutputGridSizes == 0u || familyViableForNeural)
            {
                CopyOpticalFlowProperties(mergedOfProps, *outCapabilities);
            }
            if (familyViableForNeural)
            {
                outCapabilities->opticalFlowQueueSupported = true;
            }
        }
    }

    return FFX_OK;
}
