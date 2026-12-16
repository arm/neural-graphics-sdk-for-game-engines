/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "../framework/test_framework.h"
#include "../framework/vk_test_utils.h"

#include <FidelityFX/host/backends/vk/vk_wrapper.h>
#include <FidelityFX/host/ffx_frameinterpolation.h>
#include <FidelityFX/host/ffx_opticalflow.h>
#include <ffx_api/ffx_framegeneration.hpp>
#include <ffx_api/vk/ffx_api_vk.hpp>
#include "../../sdk/src/components/opticalflow/ffx_opticalflow_trace.h"
#include "../../sdk/src/components/frameinterpolation/ffx_frameinterpolation_private.h"

#include "../../ffx-api/src/backends.h"
#include "../../ffx-api/src/vk/ffx_provider_framegenerationswapchain_vk.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

static constexpr const char* ffxLogComponentName()
{
    return "NFRUUnitTest";
}

namespace
{
    // All supported SDK target ABIs are 64-bit; pin changed public descriptors and pass values.
    static_assert(sizeof(void*) == 8);
    static_assert(FFX_API_FG_COLOR_ENCODING_LINEAR == FFX_FRAMEINTERPOLATION_COLOR_ENCODING_LINEAR);
    static_assert(FFX_API_FG_COLOR_ENCODING_PQ_ST2084 == FFX_FRAMEINTERPOLATION_COLOR_ENCODING_PQ_ST2084);
    static_assert(sizeof(ffxApiCreateContextDescFrameGenerationHdr) == 24);
    static_assert(offsetof(ffxApiCreateContextDescFrameGenerationHdr, colorEncoding) == 16);
    static_assert(offsetof(ffxApiCreateContextDescFrameGenerationHdr, referenceWhiteNits) == 20);
    static_assert(sizeof(FfxFrameInterpolationHdrDescription) == 8);
    static_assert(offsetof(FfxFrameInterpolationHdrDescription, referenceWhiteNits) == 4);
    static_assert(sizeof(ffxApiDispatchDescFrameGenerationPrepareHdr) == 24);
    static_assert(offsetof(ffxApiDispatchDescFrameGenerationPrepareHdr, exposure) == 16);
    static_assert(FFX_API_FG_DISPATCH_FLAG_ENABLE_DEBUG_CHECKING == (1u << 3u));
    static_assert(sizeof(ffxApiConfigureDescFrameGeneration) == 80);
    static_assert(alignof(ffxApiConfigureDescFrameGeneration) == 8);
    static_assert(offsetof(ffxApiConfigureDescFrameGeneration, frameID) == 72);
    static_assert(sizeof(FfxFrameGenerationConfig) == 72);
    static_assert(alignof(FfxFrameGenerationConfig) == 8);
    static_assert(offsetof(FfxFrameGenerationConfig, drawDebugPacingLines) == 64);
    static_assert(sizeof(ffxApiQueryDescFrameGenerationPrerequisites) == 24);
    static_assert(offsetof(ffxApiQueryDescFrameGenerationPrerequisites, pOutResult) == 16);
    static_assert(FFX_FG_CONTEXT_FLAG_WARP_COMPUTE == (1u << 6));
    static_assert(FFX_FG_CONTEXT_FLAG_FILL_HOLES_COMPUTE == (1u << 7));
    static_assert(FFX_FG_CONTEXT_FLAG_PRE_PROCESS_COMPUTE == (1u << 8));
    static_assert(FFX_FG_CONTEXT_FLAG_POSTPROCESS_COMPUTE == (1u << 9));
    static_assert(FFX_FG_CONTEXT_FLAG_DEBUG_VIEW_COMPUTE == (1u << 11));
    static_assert(FFX_FG_CONTEXT_FLAG_DISABLE_16BIT == (1u << 17));
    static_assert(FFX_FG_CONTEXT_FLAG_ALL_STAGES_COMPUTE == 0xBC0u);
    static_assert(sizeof(ffxApiDispatchDescFrameGenerationPrepare) == 336);
    static_assert(alignof(ffxApiDispatchDescFrameGenerationPrepare) == 8);
    static_assert(offsetof(ffxApiDispatchDescFrameGenerationPrepare, mvSimilarityRelativeThreshold) == 56);
    static_assert(offsetof(ffxApiDispatchDescFrameGenerationPrepare, frameTimeDelta) == 60);
    static_assert(offsetof(ffxApiDispatchDescFrameGenerationPrepare, depth) == 80);
    static_assert(offsetof(ffxApiDispatchDescFrameGenerationPrepare, viewProjection) == 272);
    static_assert(sizeof(FfxFrameInterpolationPrepareDescription) == 848);
    static_assert(alignof(FfxFrameInterpolationPrepareDescription) == 8);
    static_assert(offsetof(FfxFrameInterpolationPrepareDescription, mvSimilarityRelativeThreshold) == 32);
    static_assert(offsetof(FfxFrameInterpolationPrepareDescription, frameTimeDelta) == 36);
    static_assert(offsetof(FfxFrameInterpolationPrepareDescription, depth) == 56);
    static_assert(offsetof(FfxFrameInterpolationPrepareDescription, frameID) == 776);
    static_assert(offsetof(FfxFrameInterpolationPrepareDescription, viewProjection) == 784);
    static_assert(sizeof(FfxFrameInterpolationDispatchDescription) == 424);
    static_assert(alignof(FfxFrameInterpolationDispatchDescription) == 8);
    static_assert(offsetof(FfxFrameInterpolationDispatchDescription, currentBackBuffer) == 16);
    static_assert(offsetof(FfxFrameInterpolationDispatchDescription, opticalFlowVector) == 256);
    static_assert(offsetof(FfxFrameInterpolationDispatchDescription, frameTimeDelta) == 408);
    static_assert(offsetof(FfxFrameInterpolationDispatchDescription, frameID) == 416);
    static_assert(FFX_FRAMEINTERPOLATION_PASS_INIT_WARP == 0);
    static_assert(FFX_FRAMEINTERPOLATION_PASS_DOWNSAMPLE_OF_COLOUR == 1);
    static_assert(FFX_FRAMEINTERPOLATION_PASS_DOWNSAMPLE_ALL_INPUT == 2);
    static_assert(FFX_FRAMEINTERPOLATION_PASS_DOWNSAMPLE_COLOUR == 3);
    static_assert(FFX_FRAMEINTERPOLATION_PASS_WARP_MV_TP1 == 4);
    static_assert(FFX_FRAMEINTERPOLATION_PASS_WARP_FLOW_TM1 == 5);
    static_assert(FFX_FRAMEINTERPOLATION_PASS_FILL_HOLES_TM1 == 6);
    static_assert(FFX_FRAMEINTERPOLATION_PASS_PREPROCESS == 7);
    static_assert(FFX_FRAMEINTERPOLATION_PASS_NFRU_INTERPOLATION == 8);
    static_assert(FFX_FRAMEINTERPOLATION_PASS_DOWNSAMPLE_INPAINT_SEED == 9);
    static_assert(FFX_FRAMEINTERPOLATION_PASS_DOWNSAMPLE_INPAINT_MIP == 10);
    static_assert(FFX_FRAMEINTERPOLATION_PASS_INPAINT == 11);
    static_assert(FFX_FRAMEINTERPOLATION_PASS_POSTPROCESS == 12);
    static_assert(FFX_FRAMEINTERPOLATION_PASS_DEBUG_VIEW == 13);
    static_assert(FFX_FRAMEINTERPOLATION_PASS_COUNT == 15);

    static_assert(sizeof(FfxFrameInterpolationContextDescription) == 424);
    static_assert(alignof(FfxFrameInterpolationContextDescription) == 8);
    static_assert(offsetof(FfxFrameInterpolationContextDescription, mvDepthSize) == 416);
    static_assert(sizeof(FfxOpticalFlowContextDescription) == 408);
    static_assert(alignof(FfxOpticalFlowContextDescription) == 8);
    static_assert(offsetof(FfxOpticalFlowContextDescription, mvDepthSize) == 400);

    // Ignore SDK callback severity/message inputs; these tests assert return codes and image results instead.
    void ApiMessageSink(uint32_t, const char*)
    {
    }

    constexpr uint32_t kFragmentAtomicComputeFlags = FFX_API_FG_CONTEXT_FLAG_WARP_COMPUTE | FFX_API_FG_CONTEXT_FLAG_PRE_PROCESS_COMPUTE;

    uint32_t ResolveEffectiveNfruFlags(const unit_test::vk::VulkanContext& vkContext, const uint32_t flags, const bool logFallback = false)
    {
        uint32_t effectiveFlags = flags;
        if (FRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES && (effectiveFlags & kFragmentAtomicComputeFlags) != kFragmentAtomicComputeFlags &&
            !vkContext.enabledFeatures.fragmentStoresAndAtomics)
        {
            effectiveFlags |= kFragmentAtomicComputeFlags;
            if (logFallback)
            {
                std::printf("NFRU GPU test selects compute warp/preprocess because fragmentStoresAndAtomics is unavailable.\n");
            }
        }
        return effectiveFlags;
    }

    bool CheckNfruShaderCapabilities(const unit_test::vk::VulkanContext& vkContext, const uint32_t effectiveFlags, std::string& unavailableReason)
    {
        const auto& features = vkContext.enabledFeatures;
        if (!features.tensors || !features.dataGraph || !features.dataGraphOpticalFlow)
        {
            return true;
        }

        const bool preprocessUsesCompute = (effectiveFlags & FFX_API_FG_CONTEXT_FLAG_PRE_PROCESS_COMPUTE) != 0;
        const bool debugViewUsesCompute  = (effectiveFlags & FFX_API_FG_CONTEXT_FLAG_DEBUG_VIEW_COMPUTE) != 0;
        if (!unit_test::vk::CheckCommonNeuralShaderCapabilities(vkContext, preprocessUsesCompute, debugViewUsesCompute, unavailableReason))
        {
            return false;
        }
        const bool useFp16 = (effectiveFlags & FFX_API_FG_CONTEXT_FLAG_DISABLE_16BIT) == 0 && features.fp16Supported;
        if (useFp16 && !features.shaderInt16)
        {
            unavailableReason = "shaderInt16 is unavailable on the selected Vulkan device";
            return false;
        }
        if ((effectiveFlags & kFragmentAtomicComputeFlags) != kFragmentAtomicComputeFlags && !features.fragmentStoresAndAtomics)
        {
            unavailableReason = "fragmentStoresAndAtomics is unavailable on the selected Vulkan device";
            return false;
        }
        if ((effectiveFlags & FFX_API_FG_CONTEXT_FLAG_WARP_COMPUTE) != 0 && !features.shaderStorageImageExtendedFormats)
        {
            unavailableReason = "shaderStorageImageExtendedFormats is unavailable on the selected Vulkan device";
            return false;
        }
        return true;
    }

    constexpr uint32_t kFiComputeStages = FFX_API_FG_CONTEXT_FLAG_ALL_STAGES_COMPUTE;

    // Borrow an initialized Vulkan device and create an NFRU context with the supplied context flags and pixel dimensions.
    // mvDepthSize == {0, 0} selects render size; backBufferFormat selects the colour format.
    // hdrHeader optionally chains an HDR descriptor before the Vulkan backend.
    // On success, outContext owns the API context and must be destroyed before vkContext. Return the API creation status.
    ffxReturnCode_t CreateNfruContext(unit_test::vk::VulkanContext& vkContext,
                                      const uint32_t                flags,
                                      const uint32_t                displayWidth,
                                      const uint32_t                displayHeight,
                                      const uint32_t                renderWidth,
                                      const uint32_t                renderHeight,
                                      ffxContext&                   outContext,
                                      FfxApiDimensions2D            mvDepthSize      = {},
                                      uint32_t                      backBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM,
                                      ffxApiMessage                 messageCallback  = ApiMessageSink,
                                      ffxApiHeader*                 hdrHeader        = nullptr)
    {
        VkDeviceContext deviceContext{};
        deviceContext.vkDevice              = vkContext.device;
        deviceContext.vkPhysicalDevice      = vkContext.physicalDevice;
        deviceContext.vkInstance            = vkContext.instance;
        deviceContext.vkDeviceProcAddr      = vkContext.getDeviceProcAddr;
        deviceContext.vkGetInstanceProcAddr = vkContext.getInstanceProcAddr;
        if (!InitVulkanWrapper(deviceContext))
        {
            return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
        }

        auto backendDesc = unit_test::vk::BuildBackendDesc(vkContext);

        ffxApiCreateContextDescFrameGeneration createDesc{};
        createDesc.header.type      = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        createDesc.header.pNext     = reinterpret_cast<ffxApiHeader*>(&backendDesc);
        createDesc.flags            = ResolveEffectiveNfruFlags(vkContext, flags, true);
        createDesc.displaySize      = {displayWidth, displayHeight};
        createDesc.renderSize       = {renderWidth, renderHeight};
        createDesc.mvDepthSize      = mvDepthSize;
        createDesc.backBufferFormat = backBufferFormat;
        createDesc.fpMessage        = messageCallback;
        if (hdrHeader)
        {
            hdrHeader->pNext        = &backendDesc.header;
            createDesc.header.pNext = hdrHeader;
        }
        unit_test::vk::SetIdentityMatrix(createDesc.initialViewProjection);

        return ffxCreateContext(&outContext, &createDesc.header, nullptr);
    }

    // Configure an existing context for frameId using the supplied enable state and dispatch flags.
    // No swapchain or presentation callbacks are installed; return the API configuration status.
    ffxReturnCode_t ConfigureNfruContext(ffxContext& context, const bool frameGenerationEnabled, const uint32_t flags, const uint64_t frameId)
    {
        ffxApiConfigureDescFrameGeneration configureDesc{};
        configureDesc.header.type                        = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        configureDesc.header.pNext                       = nullptr;
        configureDesc.swapChain                          = nullptr;
        configureDesc.presentCallback                    = nullptr;
        configureDesc.presentCallbackUserContext         = nullptr;
        configureDesc.frameGenerationCallback            = nullptr;
        configureDesc.frameGenerationCallbackUserContext = nullptr;
        configureDesc.frameGenerationEnabled             = frameGenerationEnabled;
        configureDesc.allowAsyncWorkloads                = false;
        configureDesc.flags                              = flags;
        configureDesc.onlyPresentGenerated               = false;
        configureDesc.frameID                            = frameId;

        return ffxConfigure(&context, &configureDesc.header);
    }

    // Release a non-null API context through its owning handle; null is allowed. No destruction status is returned.
    void DestroyContextIfNeeded(ffxContext& context)
    {
        if (context)
        {
            ffxDestroyContext(&context, nullptr);
        }
    }

    struct TrackingAllocator
    {
        size_t liveAllocations  = 0;
        size_t totalAllocations = 0;
        size_t failOnAllocation = 0;

        ffxAllocationCallbacks Callbacks()
        {
            ffxAllocationCallbacks callbacks{};
            callbacks.pUserData = this;
            callbacks.alloc     = &Alloc;
            callbacks.dealloc   = &Dealloc;
            return callbacks;
        }

        static void* Alloc(void* pUserData, uint64_t size)
        {
            auto* self = static_cast<TrackingAllocator*>(pUserData);
            if (self->failOnAllocation > 0 && self->totalAllocations + 1 == self->failOnAllocation)
            {
                return nullptr;
            }
            void* memory = std::malloc(static_cast<size_t>(size));
            if (memory)
            {
                ++self->liveAllocations;
                ++self->totalAllocations;
            }
            return memory;
        }

        static void Dealloc(void* pUserData, void* pMem)
        {
            if (!pMem)
            {
                return;
            }
            auto* self = static_cast<TrackingAllocator*>(pUserData);
            if (self->liveAllocations > 0)
            {
                --self->liveAllocations;
            }
            std::free(pMem);
        }
    };

    ffxApiCreateContextDescFrameGeneration MakeFgCreateDesc(
        const uint32_t displayWidth, const uint32_t displayHeight, const uint32_t renderWidth, const uint32_t renderHeight, const uint32_t backBufferFormat)
    {
        ffxApiCreateContextDescFrameGeneration createDesc{};
        createDesc.header.type      = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        createDesc.flags            = 0;
        createDesc.displaySize      = {displayWidth, displayHeight};
        createDesc.renderSize       = {renderWidth, renderHeight};
        createDesc.backBufferFormat = backBufferFormat;
        createDesc.fpMessage        = ApiMessageSink;
        unit_test::vk::SetIdentityMatrix(createDesc.initialViewProjection);
        return createDesc;
    }

    std::vector<std::string>* g_fakeNfruMessages               = nullptr;
    uint32_t                  g_debugViewWarningCount          = 0;
    uint32_t                  g_debugViewWarningSeverityErrors = 0;

    void FakeNfruApiMessageSink(uint32_t type, const char* message)
    {
        if (message && std::strstr(message, "event=debug_view_ignored"))
        {
            if (type == static_cast<uint32_t>(FFX_MESSAGE_TYPE_WARNING))
                ++g_debugViewWarningCount;
            else
                ++g_debugViewWarningSeverityErrors;
        }
        if (g_fakeNfruMessages && message)
        {
            g_fakeNfruMessages->emplace_back(message);
        }
    }

#if !FRAMEINTERPOLATION_ENABLE_DEBUG_VIEW
    void FakeNfruHostMessageSink(FfxMsgType type, const char* message)
    {
        FakeNfruApiMessageSink(static_cast<uint32_t>(type), message);
    }
#endif

    bool HasFakeNfruMessage(const std::vector<std::string>& messages, const char* text)
    {
        return std::any_of(messages.begin(), messages.end(), [text](const std::string& message) { return message.find(text) != std::string::npos; });
    }

    struct FakeNfruBackend
    {
        FfxErrorCode             scheduleResult                 = FFX_OK;
        FfxErrorCode             executeResult                  = FFX_OK;
        FfxErrorCode             createBackendContextResult     = FFX_OK;
        FfxErrorCode             createResourceResult           = FFX_OK;
        FfxErrorCode             createPipelineResult           = FFX_OK;
        FfxErrorCode             destroyPipelineResult          = FFX_OK;
        FfxErrorCode             destroyResourceResult          = FFX_OK;
        FfxErrorCode             destroyBackendContextResult    = FFX_OK;
        FfxErrorCode             getDeviceCapabilitiesResult    = FFX_OK;
        FfxErrorCode             setMessageCallbackResult       = FFX_OK;
        FfxErrorCode             mapResourceResult              = FFX_OK;
        uint32_t                 scheduleCalls                  = 0;
        uint32_t                 executeCalls                   = 0;
        uint32_t                 createResourceCalls            = 0;
        uint32_t                 sharedDestroyResourceCalls     = 0;
        uint32_t                 failCreateResourceCall         = 0;
        uint32_t                 failCreatePipelineCall         = 0;
        uint32_t                 createPipelineCalls            = 0;
        uint32_t                 createComputePipelineCalls     = 0;
        uint32_t                 createGraphicsPipelineCalls    = 0;
        uint32_t                 createOpticalFlowPipelineCalls = 0;
        uint32_t                 activeBackendContexts          = 0;
        uint32_t                 activeResources                = 0;
        uint32_t                 activePipelines                = 0;
        uint32_t                 nextEffectContextId            = 1;
        FfxLogMessageCallback    backendMessage                 = nullptr;
        uint32_t                 constantData[512]              = {};
        FfxDeviceCapabilities    capabilities                   = {};
        std::vector<FfxResource> resources                      = {FfxResource{}};

        FakeNfruBackend()
        {
            capabilities.maximumSupportedShaderModel       = FFX_SHADER_MODEL_6_6;
            capabilities.fp16Supported                     = true;
            capabilities.tensorSupported                   = true;
            capabilities.computeSupportTensor              = true;
            capabilities.fragmentSupportTensor             = true;
            capabilities.dataGraphSupported                = true;
            capabilities.dataGraphOFSupported              = true;
            capabilities.fragmentStoresAndAtomicsSupported = true;
            capabilities.supportedOutputGridSizes          = FFX_OPTICAL_FLOW_GRID_SIZE_4X4;
            capabilities.dataGraphOFMinWidth               = 1;
            capabilities.dataGraphOFMinHeight              = 1;
            capabilities.dataGraphOFMaxWidth               = 4096;
            capabilities.dataGraphOFMaxHeight              = 4096;
        }

        static FakeNfruBackend& From(FfxInterface* backendInterface)
        {
            return *static_cast<FakeNfruBackend*>(backendInterface->device);
        }

        static bool IsValidResource(const FakeNfruBackend& backend, FfxResourceInternal resource)
        {
            return resource.internalIndex > 0 && static_cast<size_t>(resource.internalIndex) < backend.resources.size();
        }

        static FfxVersionNumber GetSDKVersion(FfxInterface*)
        {
            return FFX_SDK_MAKE_VERSION(1, 1, 1);
        }

        static FfxErrorCode GetEffectGpuMemoryUsage(FfxInterface*, FfxUInt32, FfxEffectMemoryUsage* usage)
        {
            if (usage)
            {
                *usage = {};
            }
            return FFX_OK;
        }

        static FfxErrorCode GetBackendGpuMemoryUsage(FfxInterface*, FfxEffectMemoryUsage* usage)
        {
            if (usage)
            {
                *usage = {};
            }
            return FFX_OK;
        }

        static FfxErrorCode CreateBackendContext(FfxInterface* backendInterface, FfxEffect, FfxEffectBindlessConfig*, FfxUInt32* effectContextId)
        {
            auto& backend = From(backendInterface);
            if (backend.createBackendContextResult != FFX_OK)
            {
                return backend.createBackendContextResult;
            }
            if (!effectContextId)
            {
                return FFX_ERROR_INVALID_POINTER;
            }
            *effectContextId = backend.nextEffectContextId++;
            ++backend.activeBackendContexts;
            return FFX_OK;
        }

        static FfxErrorCode GetDeviceCapabilities(FfxInterface* backendInterface, FfxDeviceCapabilities* capabilities)
        {
            auto& backend = From(backendInterface);
            if (backend.getDeviceCapabilitiesResult != FFX_OK)
            {
                return backend.getDeviceCapabilitiesResult;
            }
            if (!capabilities)
            {
                return FFX_ERROR_INVALID_POINTER;
            }
            *capabilities                        = backend.capabilities;
            backendInterface->deviceCapabilities = backend.capabilities;
            backendInterface->devCapInitialized  = true;
            return FFX_OK;
        }

        static FfxErrorCode DestroyBackendContext(FfxInterface* backendInterface, FfxUInt32)
        {
            auto& backend = From(backendInterface);
            if (backend.destroyBackendContextResult == FFX_OK && backend.activeBackendContexts > 0)
            {
                --backend.activeBackendContexts;
            }
            return backend.destroyBackendContextResult;
        }

        static FfxErrorCode CreateResource(FfxInterface*                       backendInterface,
                                           const FfxCreateResourceDescription* description,
                                           FfxUInt32,
                                           FfxResourceInternal* outResource)
        {
            auto& backend = From(backendInterface);
            ++backend.createResourceCalls;
            if (backend.createResourceResult != FFX_OK)
            {
                return backend.createResourceResult;
            }
            if (backend.failCreateResourceCall > 0 && backend.createResourceCalls == backend.failCreateResourceCall)
            {
                return FFX_ERROR_BACKEND_API_ERROR;
            }
            if (!description || !outResource)
            {
                return FFX_ERROR_INVALID_POINTER;
            }

            FfxResource resource{};
            resource.resource    = reinterpret_cast<void*>(static_cast<uintptr_t>(backend.resources.size()));
            resource.description = description->resourceDescription;
            resource.state       = description->initialState;
            if (description->name)
            {
                const size_t nameLength = std::min(std::strlen(description->name), static_cast<size_t>(FFX_RESOURCE_NAME_SIZE - 1));
                std::memcpy(resource.name, description->name, nameLength);
                resource.name[nameLength] = '\0';
            }

            outResource->internalIndex = static_cast<int32_t>(backend.resources.size());
            outResource->alignedWidth  = 0;
            backend.resources.push_back(resource);
            ++backend.activeResources;
            return FFX_OK;
        }

        static FfxErrorCode RegisterResource(FfxInterface* backendInterface, const FfxResource* resource, FfxUInt32, FfxResourceInternal* outResource)
        {
            auto& backend = From(backendInterface);
            if (!resource || !outResource)
            {
                return FFX_ERROR_INVALID_POINTER;
            }

            outResource->internalIndex = static_cast<int32_t>(backend.resources.size());
            outResource->alignedWidth  = 0;
            backend.resources.push_back(*resource);
            return FFX_OK;
        }

        static FfxResource GetResource(FfxInterface* backendInterface, FfxResourceInternal resource)
        {
            const auto& backend = From(backendInterface);
            return IsValidResource(backend, resource) ? backend.resources[resource.internalIndex] : FfxResource{};
        }

        static FfxErrorCode UnregisterResources(FfxInterface*, FfxCommandList, FfxUInt32)
        {
            return FFX_OK;
        }

        static FfxErrorCode RegisterStaticResource(FfxInterface*, const FfxStaticResourceDescription*, FfxUInt32)
        {
            return FFX_OK;
        }

        static FfxResourceDescription GetResourceDescription(FfxInterface* backendInterface, FfxResourceInternal resource)
        {
            const auto& backend = From(backendInterface);
            return IsValidResource(backend, resource) ? backend.resources[resource.internalIndex].description : FfxResourceDescription{};
        }

        static FfxErrorCode DestroyResource(FfxInterface* backendInterface, FfxResourceInternal resource, FfxUInt32 effectContextId)
        {
            auto& backend = From(backendInterface);
            if (effectContextId == 1)
            {
                ++backend.sharedDestroyResourceCalls;
            }
            if (backend.destroyResourceResult == FFX_OK && IsValidResource(backend, resource) && backend.resources[resource.internalIndex].resource != nullptr)
            {
                backend.resources[resource.internalIndex].resource = nullptr;
                if (backend.activeResources > 0)
                {
                    --backend.activeResources;
                }
            }
            return backend.destroyResourceResult;
        }

        static FfxErrorCode MapResource(FfxInterface* backendInterface, FfxResourceInternal, void** data)
        {
            if (data)
            {
                *data = nullptr;
            }
            return From(backendInterface).mapResourceResult;
        }

        static FfxErrorCode UnmapResource(FfxInterface*, FfxResourceInternal)
        {
            return FFX_OK;
        }

        static FfxErrorCode StageConstantBufferData(FfxInterface* backendInterface, void* data, FfxUInt32 size, FfxConstantBuffer* constantBuffer)
        {
            auto& backend = From(backendInterface);
            if (!constantBuffer || (size > 0 && !data))
            {
                return FFX_ERROR_INVALID_POINTER;
            }

            const size_t bytesToCopy = std::min<size_t>(size, sizeof(backend.constantData));
            std::memset(backend.constantData, 0, sizeof(backend.constantData));
            if (bytesToCopy > 0)
            {
                std::memcpy(backend.constantData, data, bytesToCopy);
            }
            constantBuffer->data            = backend.constantData;
            constantBuffer->num32BitEntries = static_cast<uint32_t>((bytesToCopy + sizeof(uint32_t) - 1) / sizeof(uint32_t));
            return FFX_OK;
        }

        static FfxErrorCode CreatePipeline(
            FfxInterface* backendInterface, FfxEffect effect, FfxPass pass, uint32_t, const FfxPipelineDescription*, FfxUInt32, FfxPipelineState* outPipeline)
        {
            auto& backend = From(backendInterface);
            ++backend.createPipelineCalls;
            if (backend.createPipelineResult != FFX_OK)
            {
                return backend.createPipelineResult;
            }
            if (backend.failCreatePipelineCall > 0 && backend.createPipelineCalls == backend.failCreatePipelineCall)
            {
                return FFX_ERROR_BACKEND_API_ERROR;
            }
            if (!outPipeline)
            {
                return FFX_ERROR_INVALID_POINTER;
            }
            *outPipeline          = {};
            outPipeline->pipeline = reinterpret_cast<FfxPipeline>(static_cast<uintptr_t>(1));
            if (effect == ARM_EFFECT_FRAMEINTERPOLATION &&
                (pass == FFX_FRAMEINTERPOLATION_PASS_DOWNSAMPLE_INPAINT_SEED || pass == FFX_FRAMEINTERPOLATION_PASS_DOWNSAMPLE_INPAINT_MIP))
            {
                outPipeline->srvTextureCount = outPipeline->uavTextureCount = 1;
                std::snprintf(outPipeline->srvTextureBindings[0].name,
                              sizeof(outPipeline->srvTextureBindings[0].name),
                              "%s",
                              pass == FFX_FRAMEINTERPOLATION_PASS_DOWNSAMPLE_INPAINT_SEED ? "r_inpaint_seed" : "r_inpaint_source");
                std::snprintf(outPipeline->uavTextureBindings[0].name, sizeof(outPipeline->uavTextureBindings[0].name), "%s", "rw_inpaint_destination");
            }
            ++backend.activePipelines;
            return FFX_OK;
        }

        static FfxErrorCode CreateComputePipeline(FfxInterface*                 backendInterface,
                                                  FfxEffect                     effect,
                                                  FfxPass                       pass,
                                                  uint32_t                      permutationOptions,
                                                  const FfxPipelineDescription* pipelineDescription,
                                                  FfxUInt32                     effectContextId,
                                                  FfxPipelineState*             outPipeline)
        {
            ++From(backendInterface).createComputePipelineCalls;
            return CreatePipeline(backendInterface, effect, pass, permutationOptions, pipelineDescription, effectContextId, outPipeline);
        }

        static FfxErrorCode CreateGraphicsPipeline(FfxInterface*                 backendInterface,
                                                   FfxEffect                     effect,
                                                   FfxPass                       pass,
                                                   uint32_t                      permutationOptions,
                                                   const FfxPipelineDescription* pipelineDescription,
                                                   FfxUInt32                     effectContextId,
                                                   FfxPipelineState*             outPipeline)
        {
            ++From(backendInterface).createGraphicsPipelineCalls;
            return CreatePipeline(backendInterface, effect, pass, permutationOptions, pipelineDescription, effectContextId, outPipeline);
        }

        static FfxErrorCode CreateDataGraphPipeline(FfxInterface*                 backendInterface,
                                                    FfxEffect                     effect,
                                                    FfxPass                       pass,
                                                    uint32_t                      permutationOptions,
                                                    const FfxPipelineDescription* pipelineDescription,
                                                    FfxUInt32                     effectContextId,
                                                    FfxUInt32,
                                                    FfxUInt32,
                                                    FfxPipelineState* outPipeline)
        {
            return CreatePipeline(backendInterface, effect, pass, permutationOptions, pipelineDescription, effectContextId, outPipeline);
        }

        static FfxErrorCode CreateOpticalFlowPipeline(
            FfxInterface* backendInterface, const char*, const FfxOpticalFlowDescription&, FfxUInt32, FfxPipelineState* outPipeline)
        {
            ++From(backendInterface).createOpticalFlowPipelineCalls;
            return CreatePipeline(backendInterface, static_cast<FfxEffect>(0), static_cast<FfxPass>(0), 0, nullptr, 0, outPipeline);
        }

        static FfxErrorCode DestroyPipeline(FfxInterface* backendInterface, FfxPipelineState* pipeline, FfxUInt32)
        {
            auto& backend = From(backendInterface);
            if (pipeline && pipeline->pipeline != nullptr)
            {
                *pipeline = {};
                if (backend.activePipelines > 0)
                {
                    --backend.activePipelines;
                }
            }
            return backend.destroyPipelineResult;
        }

        static FfxErrorCode ScheduleGpuJob(FfxInterface* backendInterface, const FfxGpuJobDescription*)
        {
            auto& backend = From(backendInterface);
            ++backend.scheduleCalls;
            return backend.scheduleResult;
        }

        static FfxErrorCode ExecuteGpuJobs(FfxInterface* backendInterface, FfxCommandList, FfxUInt32)
        {
            auto& backend = From(backendInterface);
            ++backend.executeCalls;
            return backend.executeResult;
        }

        static FfxErrorCode SetMessageCallback(FfxInterface* backendInterface, FfxLogMessageCallback callback)
        {
            auto& backend          = From(backendInterface);
            backend.backendMessage = callback;
            return backend.setMessageCallbackResult;
        }

        static void RegisterConstantBufferAllocator(FfxInterface*, FfxConstantBufferAllocator)
        {
        }

        static void BackendMessage(FfxMsgType, const char*)
        {
        }

        FfxInterface MakeInterface()
        {
            FfxInterface backendInterface{};
            backendInterface.fpSetMessageCallback              = &SetMessageCallback;
            backendInterface.fpGetSDKVersion                   = &GetSDKVersion;
            backendInterface.fpGetEffectGpuMemoryUsage         = &GetEffectGpuMemoryUsage;
            backendInterface.fpGetBackendGpuMemoryUsage        = &GetBackendGpuMemoryUsage;
            backendInterface.fpCreateBackendContext            = &CreateBackendContext;
            backendInterface.fpGetDeviceCapabilities           = &GetDeviceCapabilities;
            backendInterface.fpDestroyBackendContext           = &DestroyBackendContext;
            backendInterface.fpCreateResource                  = &CreateResource;
            backendInterface.fpRegisterResource                = &RegisterResource;
            backendInterface.fpGetResource                     = &GetResource;
            backendInterface.fpUnregisterResources             = &UnregisterResources;
            backendInterface.fpRegisterStaticResource          = &RegisterStaticResource;
            backendInterface.fpGetResourceDescription          = &GetResourceDescription;
            backendInterface.fpDestroyResource                 = &DestroyResource;
            backendInterface.fpMapResource                     = &MapResource;
            backendInterface.fpUnmapResource                   = &UnmapResource;
            backendInterface.fpStageConstantBufferDataFunc     = &StageConstantBufferData;
            backendInterface.fpCreateComputePipeline           = &CreateComputePipeline;
            backendInterface.fpCreateGraphicsPipeline          = &CreateGraphicsPipeline;
            backendInterface.fpCreateDataGraphPipeline         = &CreateDataGraphPipeline;
            backendInterface.fpCreateOpticalFlowPipeline       = &CreateOpticalFlowPipeline;
            backendInterface.fpDestroyPipeline                 = &DestroyPipeline;
            backendInterface.fpScheduleGpuJob                  = &ScheduleGpuJob;
            backendInterface.fpExecuteGpuJobs                  = &ExecuteGpuJobs;
            backendInterface.fpRegisterConstantBufferAllocator = &RegisterConstantBufferAllocator;
            backendInterface.fpMessage                         = &BackendMessage;
            backendInterface.device                            = this;
            return backendInterface;
        }

        ffxCreateBackendTestDesc MakeBackendDesc()
        {
            ffxCreateBackendTestDesc backendDesc{};
            backendDesc.header.type      = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_TEST;
            backendDesc.header.pNext     = nullptr;
            backendDesc.backendInterface = MakeInterface();
            return backendDesc;
        }
    };

    ffxReturnCode_t CreateFakeNfruContext(FakeNfruBackend& backend,
                                          const uint32_t   flags,
                                          ffxContext&      outContext,
                                          const uint32_t   backBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM,
                                          ffxApiHeader*    extension        = nullptr)
    {
        auto backendDesc         = backend.MakeBackendDesc();
        backendDesc.header.pNext = extension;
        auto createDesc          = MakeFgCreateDesc(192, 192, 96, 96, backBufferFormat);
        createDesc.header.pNext  = reinterpret_cast<ffxApiHeader*>(&backendDesc.header);
        createDesc.flags         = flags;
        createDesc.fpMessage     = FakeNfruApiMessageSink;
        outContext               = nullptr;
        return ffxCreateContext(&outContext, &createDesc.header, nullptr);
    }

    FfxApiResource MakeFakeApiResource(const uint32_t width, const uint32_t height, const uint32_t format, const uint32_t usage, const uint32_t state)
    {
        FfxApiResource resource{};
        resource.resource             = reinterpret_cast<void*>(static_cast<uintptr_t>(1));
        resource.description.type     = FFX_API_RESOURCE_TYPE_TEXTURE2D;
        resource.description.format   = format;
        resource.description.width    = width;
        resource.description.height   = height;
        resource.description.depth    = 1;
        resource.description.mipCount = 1;
        resource.description.flags    = FFX_API_RESOURCE_FLAGS_NONE;
        resource.description.usage    = usage;
        resource.state                = state;
        return resource;
    }

    FfxResource MakeFakeOpticalFlowResource(uintptr_t& nextResourceHandle, FfxDimensions2D size, FfxSurfaceFormat format, FfxResourceUsage usage)
    {
        FfxResource resource{};
        resource.resource             = reinterpret_cast<void*>(nextResourceHandle++);
        resource.description.type     = FFX_RESOURCE_TYPE_TEXTURE2D;
        resource.description.format   = format;
        resource.description.width    = size.width;
        resource.description.height   = size.height;
        resource.description.depth    = 1;
        resource.description.mipCount = 1;
        resource.description.flags    = FFX_RESOURCE_FLAGS_NONE;
        resource.description.usage    = usage;
        resource.state                = FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ;
        return resource;
    }

    ffxApiDispatchDescFrameGenerationPrepare MakeFakePrepareDesc(const uint64_t frameId, const bool includeDepthHistory)
    {
        ffxApiDispatchDescFrameGenerationPrepare prepareDesc{};
        prepareDesc.header.type             = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE;
        prepareDesc.frameID                 = frameId;
        prepareDesc.commandList             = reinterpret_cast<void*>(static_cast<uintptr_t>(1));
        prepareDesc.motionVectorScale       = {96.0f, 96.0f};
        prepareDesc.frameTimeDelta          = 16.6f;
        prepareDesc.cameraNear              = 0.1f;
        prepareDesc.cameraFar               = 1000.0f;
        prepareDesc.cameraFovAngleVertical  = 1.2f;
        prepareDesc.viewSpaceToMetersFactor = 1.0f;
        prepareDesc.depth =
            MakeFakeApiResource(96, 96, FFX_API_SURFACE_FORMAT_R32_FLOAT, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        prepareDesc.motionVectors =
            MakeFakeApiResource(96, 96, FFX_API_SURFACE_FORMAT_R16G16_FLOAT, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        if (includeDepthHistory)
        {
            prepareDesc.depthTm1 =
                MakeFakeApiResource(96, 96, FFX_API_SURFACE_FORMAT_R32_FLOAT, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        }
        unit_test::vk::SetIdentityMatrix(prepareDesc.viewProjection);
        return prepareDesc;
    }

    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): Keep the same frame-ID-first convention as FakeDispatch and MakeFakePrepareDesc.
    ffxApiDispatchDescFrameGeneration MakeFakeDispatchDesc(const uint64_t frameId, const uint32_t format = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM)
    {
        static uint8_t                    commandListToken;
        ffxApiDispatchDescFrameGeneration dispatchDesc{};
        dispatchDesc.header.type        = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
        dispatchDesc.commandList        = &commandListToken;
        dispatchDesc.presentColor       = MakeFakeApiResource(192, 192, format, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        dispatchDesc.outputs[0]         = MakeFakeApiResource(192, 192, format, FFX_API_RESOURCE_USAGE_UAV, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        dispatchDesc.numGeneratedFrames = 1;
        dispatchDesc.reset              = true;
        dispatchDesc.frameID            = frameId;
        return dispatchDesc;
    }

    ffxReturnCode_t FakePrepare(ffxContext& context, const uint64_t frameId, const bool includeDepthHistory)
    {
        auto prepareDesc = MakeFakePrepareDesc(frameId, includeDepthHistory);
        return ffxDispatch(&context, &prepareDesc.header);
    }

    ffxReturnCode_t FakeDispatch(ffxContext& context, const uint64_t frameId, const uint32_t format = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM)
    {
        auto dispatchDesc = MakeFakeDispatchDesc(frameId, format);
        return ffxDispatch(&context, &dispatchDesc.header);
    }

    struct FakeNfruContextGuard
    {
        ffxContext context = nullptr;
        ~FakeNfruContextGuard()
        {
            DestroyContextIfNeeded(context);
        }
    };

    struct FakeNfruMessageCapture
    {
        explicit FakeNfruMessageCapture(std::vector<std::string>& messages)
        {
            g_fakeNfruMessages = &messages;
        }
        ~FakeNfruMessageCapture()
        {
            g_fakeNfruMessages = nullptr;
        }
    };

}  // namespace

UNIT_TEST_CASE(nfru_provider_fake_backend, hdr_create_descriptors_validate_without_allocating)
{
    struct Variant
    {
        const char* diagnostic;
        uint32_t    flags;
        uint32_t    encoding;
        bool        duplicate;
        uint32_t    backBufferFormat = FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    };
    const uint32_t hdrFlag    = FFX_API_FG_CONTEXT_FLAG_ENABLE_HIGH_DYNAMIC_RANGE;
    const Variant  variants[] = {
        {"requires ENABLE_HIGH_DYNAMIC_RANGE", 0, FFX_API_FG_COLOR_ENCODING_LINEAR, false, FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM},
        {"encoding must be", hdrFlag, 2, false},
        {"referenceWhiteNits", hdrFlag, FFX_API_FG_COLOR_ENCODING_PQ_ST2084, false},
        {"only one HDR descriptor", hdrFlag, FFX_API_FG_COLOR_ENCODING_LINEAR, true},
        {"backbuffer", hdrFlag, FFX_API_FG_COLOR_ENCODING_LINEAR, false, FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM},
        {"backbuffer", hdrFlag, FFX_API_FG_COLOR_ENCODING_LINEAR, false, FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT},
    };
    for (const auto& variant : variants)
    {
        FakeNfruBackend                          backend;
        FakeNfruContextGuard                     context;
        std::vector<std::string>                 messages;
        FakeNfruMessageCapture                   capture(messages);
        ffx::CreateContextDescFrameGenerationHdr hdr{};
        ffx::CreateContextDescFrameGenerationHdr duplicate{};
        hdr.colorEncoding = variant.encoding;
        hdr.header.pNext  = variant.duplicate ? &duplicate.header : nullptr;
        UNIT_TEST_CHECK(CreateFakeNfruContext(backend, variant.flags, context.context, variant.backBufferFormat, &hdr.header) ==
                        FFX_API_RETURN_ERROR_PARAMETER);
        UNIT_TEST_CHECK(context.context == nullptr);
        UNIT_TEST_CHECK(backend.createResourceCalls == 0 && backend.createPipelineCalls == 0 && backend.activeBackendContexts == 0);
        UNIT_TEST_CHECK(HasFakeNfruMessage(messages, variant.diagnostic));
    }

    for (const uint32_t hdrFormat :
         {FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, FFX_API_SURFACE_FORMAT_B10G10R10A2_UNORM, FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM})
    {
        FakeNfruBackend                          backend;
        FakeNfruContextGuard                     context;
        ffx::CreateContextDescFrameGenerationHdr hdr{};
        const uint32_t flags = hdrFlag | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR;
        UNIT_TEST_CHECK(CreateFakeNfruContext(backend, flags, context.context, hdrFormat, &hdr.header) == FFX_API_RETURN_OK);
        hdr.colorEncoding = 2;
        hdr.header.pNext  = &hdr.header;
        UNIT_TEST_CHECK(FakePrepare(context.context, 1, true) == FFX_API_RETURN_OK);
        auto dispatch = MakeFakeDispatchDesc(1, hdrFormat);
        dispatch.outputs[0].description.usage |= FFX_API_RESOURCE_USAGE_RENDERTARGET;
        UNIT_TEST_CHECK(ffxDispatch(&context.context, &dispatch.header) == FFX_API_RETURN_OK);
    }
    return true;
}

UNIT_TEST_CASE(nfru_provider_fake_backend, hdr_fp16_format_limits_and_mismatch_validation)
{
    FakeNfruBackend          backend;
    FakeNfruContextGuard     context;
    std::vector<std::string> messages;
    FakeNfruMessageCapture   capture(messages);
    const uint32_t           flags = FFX_API_FG_CONTEXT_FLAG_ENABLE_HIGH_DYNAMIC_RANGE | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH;
    UNIT_TEST_CHECK(CreateFakeNfruContext(backend, flags, context.context, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT) == FFX_API_RETURN_OK);

    // R11G11B10 history and output must not enter the FP16 HDR context.
    auto badPrepare = MakeFakePrepareDesc(1, true);
    badPrepare.colorTm1 =
        MakeFakeApiResource(192, 192, FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    UNIT_TEST_CHECK(ffxDispatch(&context.context, &badPrepare.header) == FFX_API_RETURN_ERROR_PARAMETER);

    uint64_t frameId = 1;
    for (const float exposure : {0.25f, 1.0f, 4.0f, 16.0f, std::numeric_limits<float>::min(), 1.0f / std::numeric_limits<float>::min()})
    {
        auto                                       prepare = MakeFakePrepareDesc(frameId, true);
        ffx::DispatchDescFrameGenerationPrepareHdr hdr{};
        hdr.exposure         = exposure;
        prepare.header.pNext = &hdr.header;
        prepare.colorTm1     = MakeFakeApiResource(
            192, 192, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        UNIT_TEST_CHECK(ffxDispatch(&context.context, &prepare.header) == FFX_API_RETURN_OK);

        if (frameId == 1)
        {
            auto badDispatch                          = MakeFakeDispatchDesc(frameId, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT);
            badDispatch.outputs[0].description.format = FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT;
            UNIT_TEST_CHECK(ffxDispatch(&context.context, &badDispatch.header) == FFX_API_RETURN_ERROR_PARAMETER);
        }

        auto dispatch  = MakeFakeDispatchDesc(frameId, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT);
        dispatch.reset = frameId == 1;
        UNIT_TEST_CHECK(ffxDispatch(&context.context, &dispatch.header) == FFX_API_RETURN_OK);
        FrameInterpolationConstants constants{};
        std::memcpy(&constants, backend.constantData, sizeof(constants));
        UNIT_TEST_CHECK(constants.hdrExposure[0] == exposure);
        UNIT_TEST_CHECK(std::isfinite(constants.hdrExposure[1]) && constants.hdrExposure[1] > 0.0f);
        UNIT_TEST_CHECK(constants.hdrExposure[2] > 0.0f && constants.hdrExposure[2] <= 65504.0f);
        UNIT_TEST_CHECK(static_cast<double>(constants.hdrExposure[2]) * exposure <= 65504.0);
        const double mappedLimit = constants.hdrExposure[3];
        UNIT_TEST_CHECK(mappedLimit > 0.0 && mappedLimit < 1.0);
        UNIT_TEST_CHECK(mappedLimit / (1.0 - mappedLimit) <= 65504.0);
        ++frameId;
    }
    return true;
}

UNIT_TEST_CASE(nfru_provider_fake_backend, hdr_prepare_rejects_invalid_extensions_and_allows_retry)
{
    FakeNfruBackend          backend;
    FakeNfruContextGuard     context;
    std::vector<std::string> messages;
    FakeNfruMessageCapture   capture(messages);
    const uint32_t           flags =
        FFX_API_FG_CONTEXT_FLAG_ENABLE_HIGH_DYNAMIC_RANGE | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR;
    UNIT_TEST_CHECK(CreateFakeNfruContext(backend, flags, context.context, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT) == FFX_API_RETURN_OK);
    ffx::DispatchDescFrameGenerationPrepareHdr hdr{};
    ffx::ConfigureDescFrameGeneration          configure{};
    configure.flags        = FFX_API_FG_DISPATCH_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
    configure.header.pNext = &hdr.header;
    UNIT_TEST_CHECK(ffxConfigure(&context.context, &configure.header) == FFX_API_RETURN_ERROR_PARAMETER);
    configure.header.pNext = nullptr;
    UNIT_TEST_CHECK(ffxConfigure(&context.context, &configure.header) == FFX_API_RETURN_OK);
    FfxApiEffectMemoryUsage                        usage{};
    ffx::QueryDescFrameGenerationGetGPUMemoryUsage query{};
    query.gpuMemoryUsageFrameGeneration = &usage;
    query.header.pNext                  = &hdr.header;
    UNIT_TEST_CHECK(ffxQuery(&context.context, &query.header) == FFX_API_RETURN_ERROR_PARAMETER);
    query.header.pNext = nullptr;
    UNIT_TEST_CHECK(ffxQuery(&context.context, &query.header) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(HasFakeNfruMessage(messages, "hdr_descriptor_wrong_operation"));
    for (const float value : {std::numeric_limits<float>::quiet_NaN(),
                              std::numeric_limits<float>::infinity(),
                              -std::numeric_limits<float>::infinity(),
                              std::numeric_limits<float>::denorm_min(),
                              std::numeric_limits<float>::max()})
    {
        auto prepare           = MakeFakePrepareDesc(1, true);
        hdr.exposure           = value;
        prepare.header.pNext   = &hdr.header;
        const size_t resources = backend.resources.size();
        UNIT_TEST_CHECK(ffxDispatch(&context.context, &prepare.header) == FFX_API_RETURN_ERROR_PARAMETER);
        UNIT_TEST_CHECK(backend.resources.size() == resources && backend.scheduleCalls == 0);
        UNIT_TEST_CHECK(HasFakeNfruMessage(messages, "invalid_hdr_exposure"));
    }
    auto                                       prepare = MakeFakePrepareDesc(1, true);
    ffx::DispatchDescFrameGenerationPrepareHdr duplicate{};
    hdr.exposure         = 1.0f;
    hdr.header.pNext     = &duplicate.header;
    prepare.header.pNext = &hdr.header;
    UNIT_TEST_CHECK(ffxDispatch(&context.context, &prepare.header) == FFX_API_RETURN_ERROR_PARAMETER);
    hdr.header.pNext = nullptr;
    ffx::CreateContextDescFrameGenerationHdr misplaced{};
    prepare.header.pNext = &misplaced.header;
    UNIT_TEST_CHECK(ffxDispatch(&context.context, &prepare.header) == FFX_API_RETURN_ERROR_PARAMETER);
    prepare.header.pNext = &hdr.header;
    UNIT_TEST_CHECK(ffxDispatch(&context.context, &prepare.header) == FFX_API_RETURN_OK);
    auto dispatch                          = MakeFakeDispatchDesc(1, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT);
    dispatch.outputs[0].description.format = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
    UNIT_TEST_CHECK(ffxDispatch(&context.context, &dispatch.header) == FFX_API_RETURN_ERROR_PARAMETER);
    dispatch.outputs[0].description.format   = FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    dispatch.presentColor.description.format = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
    UNIT_TEST_CHECK(ffxDispatch(&context.context, &dispatch.header) == FFX_API_RETURN_ERROR_PARAMETER);
    dispatch.presentColor.description.format = FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    dispatch.outputs[0].description.width    = 191;
    UNIT_TEST_CHECK(ffxDispatch(&context.context, &dispatch.header) == FFX_API_RETURN_ERROR_PARAMETER);
    dispatch.outputs[0].description.width = 192;
    dispatch.header.pNext                 = &hdr.header;
    UNIT_TEST_CHECK(ffxDispatch(&context.context, &dispatch.header) == FFX_API_RETURN_ERROR_PARAMETER);
    dispatch.header.pNext = nullptr;
    UNIT_TEST_CHECK(ffxDispatch(&context.context, &dispatch.header) == FFX_API_RETURN_OK);

    FakeNfruBackend      sdrBackend;
    FakeNfruContextGuard sdrContext;
    UNIT_TEST_CHECK(CreateFakeNfruContext(sdrBackend, flags & ~FFX_API_FG_CONTEXT_FLAG_ENABLE_HIGH_DYNAMIC_RANGE, sdrContext.context) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(ffxDispatch(&sdrContext.context, &prepare.header) == FFX_API_RETURN_ERROR_PARAMETER);
    prepare.header.pNext = nullptr;
    UNIT_TEST_CHECK(ffxDispatch(&sdrContext.context, &prepare.header) == FFX_API_RETURN_OK);

    FakeNfruBackend      externalBackend;
    FakeNfruContextGuard externalContext;
    UNIT_TEST_CHECK(CreateFakeNfruContext(externalBackend,
                                          flags & ~FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR,
                                          externalContext.context,
                                          FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT) == FFX_API_RETURN_OK);
    auto externalPrepare         = MakeFakePrepareDesc(1, true);
    externalPrepare.header.pNext = &hdr.header;
    externalPrepare.colorTm1 =
        MakeFakeApiResource(192, 192, FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    const size_t resourceCount = externalBackend.resources.size();
    UNIT_TEST_CHECK(ffxDispatch(&externalContext.context, &externalPrepare.header) == FFX_API_RETURN_ERROR_PARAMETER);
    UNIT_TEST_CHECK(externalBackend.resources.size() == resourceCount);
    externalPrepare.colorTm1.description.format = FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    UNIT_TEST_CHECK(ffxDispatch(&externalContext.context, &externalPrepare.header) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(FakeDispatch(externalContext.context, 1, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT) == FFX_API_RETURN_OK);
    return true;
}

UNIT_TEST_CASE(nfru_provider_fake_backend, hdr_exposure_snapshot_defaults_and_pipeline_lifetime)
{
    FakeNfruBackend          backend;
    FakeNfruContextGuard     context;
    std::vector<std::string> messages;
    FakeNfruMessageCapture   capture(messages);
    const uint32_t           flags =
        FFX_API_FG_CONTEXT_FLAG_ENABLE_HIGH_DYNAMIC_RANGE | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR;
    UNIT_TEST_CHECK(CreateFakeNfruContext(backend, flags, context.context, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(
        ConfigureNfruContext(context.context, true, FFX_API_FG_DISPATCH_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY | FFX_API_FG_DISPATCH_FLAG_ENABLE_DEBUG_CHECKING, 1) ==
        FFX_API_RETURN_OK);
    const uint32_t pipelineCount = backend.createPipelineCalls;
    uint64_t       frameId       = 1;
    for (const float value : {0.25f, 4.0f, 1.0f, 0.0f, -1.0f})
    {
        auto                                       prepare = MakeFakePrepareDesc(frameId, true);
        ffx::DispatchDescFrameGenerationPrepareHdr hdr{};
        hdr.exposure         = value;
        prepare.header.pNext = &hdr.header;
        UNIT_TEST_CHECK(ffxDispatch(&context.context, &prepare.header) == FFX_API_RETURN_OK);
        hdr.exposure     = std::numeric_limits<float>::quiet_NaN();
        hdr.header.pNext = &hdr.header;
        auto dispatch    = MakeFakeDispatchDesc(frameId, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT);
        dispatch.reset   = frameId == 4;
        UNIT_TEST_CHECK(ffxDispatch(&context.context, &dispatch.header) == FFX_API_RETURN_OK);
        FrameInterpolationConstants constants{};
        std::memcpy(&constants, backend.constantData, sizeof(constants));
        const float expected = value > 0.0f ? value : static_cast<float>(std::exp(2.0));
        UNIT_TEST_CHECK(constants.hdrExposure[0] == expected);
        UNIT_TEST_CHECK(std::abs(constants.hdrExposure[1] * expected - 1.0f) < 1e-6f);
        UNIT_TEST_CHECK(constants.hdrExposure[2] > 0.0f && static_cast<double>(constants.hdrExposure[2]) * expected <= 65504.0);
        UNIT_TEST_CHECK(constants.hdrExposure[3] < 1.0f);
        UNIT_TEST_CHECK(backend.createPipelineCalls == pipelineCount);
        UNIT_TEST_CHECK(constants._Reset == (frameId == 1 || frameId == 4));
        if (value <= 0.0f)
            UNIT_TEST_CHECK(HasFakeNfruMessage(messages, "non_positive_hdr_exposure"));
        ++frameId;
    }
    UNIT_TEST_CHECK(FakePrepare(context.context, frameId, true) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(FakeDispatch(context.context, frameId, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT) == FFX_API_RETURN_OK);
    FrameInterpolationConstants constants{};
    std::memcpy(&constants, backend.constantData, sizeof(constants));
    UNIT_TEST_CHECK(constants.hdrExposure[0] == static_cast<float>(std::exp(2.0)));
    UNIT_TEST_CHECK(std::count_if(messages.begin(), messages.end(), [](const std::string& message) {
                        return message.find("event=hdr_exposure_default") != std::string::npos;
                    }) == 1);
    UNIT_TEST_CHECK(HasFakeNfruMessage(messages, "event=hdr_prepared_parameters exposure=0.25"));
    return true;
}

UNIT_TEST_CASE(nfru_provider_fake_backend, rejects_unmatched_and_duplicate_frames)
{
    std::vector<std::string> messages;
    struct MessageCaptureGuard
    {
        explicit MessageCaptureGuard(std::vector<std::string>* captured)
        {
            g_fakeNfruMessages = captured;
        }
        ~MessageCaptureGuard()
        {
            g_fakeNfruMessages = nullptr;
        }
    } messageCapture(&messages);

    FakeNfruBackend backend;
    struct ContextGuard
    {
        ffxContext context = nullptr;
        ~ContextGuard()
        {
            DestroyContextIfNeeded(context);
        }
    } contextGuard;

    const uint32_t flags = FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR;
    UNIT_TEST_CHECK(CreateFakeNfruContext(backend, flags, contextGuard.context) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(ConfigureNfruContext(contextGuard.context, true, FFX_API_FG_DISPATCH_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY, 1) == FFX_API_RETURN_OK);

    UNIT_TEST_CHECK(FakeDispatch(contextGuard.context, 1) == FFX_API_RETURN_ERROR_PARAMETER);
    UNIT_TEST_CHECK(FakePrepare(contextGuard.context, 1, true) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(FakePrepare(contextGuard.context, 2, true) == FFX_API_RETURN_ERROR_PARAMETER);
    UNIT_TEST_CHECK(FakeDispatch(contextGuard.context, 2) == FFX_API_RETURN_ERROR_PARAMETER);
    UNIT_TEST_CHECK(backend.scheduleCalls == 0);
    return true;
}

UNIT_TEST_CASE(nfru_provider_fake_backend, retries_after_prepare_validation)
{
    FakeNfruBackend backend;
    struct ContextGuard
    {
        ffxContext context = nullptr;
        ~ContextGuard()
        {
            DestroyContextIfNeeded(context);
        }
    } contextGuard;

    UNIT_TEST_CHECK(CreateFakeNfruContext(backend, FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR, contextGuard.context) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(ConfigureNfruContext(contextGuard.context, true, FFX_API_FG_DISPATCH_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY, 1) == FFX_API_RETURN_OK);

    UNIT_TEST_CHECK(FakePrepare(contextGuard.context, 1, false) == FFX_API_RETURN_ERROR_PARAMETER);
    UNIT_TEST_CHECK(FakePrepare(contextGuard.context, 1, true) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(FakeDispatch(contextGuard.context, 1) == FFX_API_RETURN_OK);
    return true;
}

UNIT_TEST_CASE(nfru_provider_fake_backend, maps_invalid_prepare_arguments_to_parameter_error)
{
    FakeNfruBackend backend;
    struct ContextGuard
    {
        ffxContext context = nullptr;
        ~ContextGuard()
        {
            DestroyContextIfNeeded(context);
        }
    } contextGuard;

    const uint32_t flags = FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR;
    UNIT_TEST_CHECK(CreateFakeNfruContext(backend, flags, contextGuard.context) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(ConfigureNfruContext(contextGuard.context, true, FFX_API_FG_DISPATCH_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY, 1) == FFX_API_RETURN_OK);

    auto prepareDesc                          = MakeFakePrepareDesc(1, true);
    prepareDesc.mvSimilarityRelativeThreshold = std::numeric_limits<float>::infinity();
    const size_t   resourceCount              = backend.resources.size();
    const uint32_t scheduleCalls              = backend.scheduleCalls;

    UNIT_TEST_CHECK(ffxDispatch(&contextGuard.context, &prepareDesc.header) == FFX_API_RETURN_ERROR_PARAMETER);
    UNIT_TEST_CHECK(backend.resources.size() == resourceCount);
    UNIT_TEST_CHECK(backend.scheduleCalls == scheduleCalls);
    return true;
}

UNIT_TEST_CASE(nfru_provider_fake_backend, reports_partial_cleanup_failure)
{
    std::vector<std::string> messages;
    struct MessageCaptureGuard
    {
        explicit MessageCaptureGuard(std::vector<std::string>* captured)
        {
            g_fakeNfruMessages = captured;
        }
        ~MessageCaptureGuard()
        {
            g_fakeNfruMessages = nullptr;
        }
    } messageCapture(&messages);

    FakeNfruBackend backend;
    backend.createResourceResult        = FFX_ERROR_BACKEND_API_ERROR;
    backend.destroyBackendContextResult = FFX_ERROR_BACKEND_API_ERROR;
    ffxContext context                  = nullptr;

    UNIT_TEST_CHECK(CreateFakeNfruContext(backend, FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR, context) ==
                    FFX_API_RETURN_ERROR_RUNTIME_ERROR);
    UNIT_TEST_CHECK(context == nullptr);
    UNIT_TEST_CHECK(HasFakeNfruMessage(messages, "event=context_destroy result=failed"));
    UNIT_TEST_CHECK(!HasFakeNfruMessage(messages, "event=context_create"));
    UNIT_TEST_CHECK(!HasFakeNfruMessage(messages, "event=context_pipeline"));
    return true;
}

UNIT_TEST_CASE(nfru_provider_fake_backend, rejects_after_schedule_failure)
{
    FakeNfruBackend backend;
    struct ContextGuard
    {
        ffxContext context = nullptr;
        ~ContextGuard()
        {
            DestroyContextIfNeeded(context);
        }
    } contextGuard;

    const uint32_t flags = FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR;
    UNIT_TEST_CHECK(CreateFakeNfruContext(backend, flags, contextGuard.context) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(ConfigureNfruContext(contextGuard.context, true, FFX_API_FG_DISPATCH_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY, 1) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(FakePrepare(contextGuard.context, 1, true) == FFX_API_RETURN_OK);

    backend.scheduleResult = FFX_ERROR_BACKEND_API_ERROR;
    UNIT_TEST_CHECK(FakeDispatch(contextGuard.context, 1) == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
    backend.scheduleResult = FFX_OK;
    UNIT_TEST_CHECK(FakePrepare(contextGuard.context, 2, true) == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
    return true;
}

UNIT_TEST_CASE(nfru_provider_fake_backend, rejects_after_execute_failure)
{
    FakeNfruBackend backend;
    struct ContextGuard
    {
        ffxContext context = nullptr;
        ~ContextGuard()
        {
            DestroyContextIfNeeded(context);
        }
    } contextGuard;

    const uint32_t flags = FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR;
    UNIT_TEST_CHECK(CreateFakeNfruContext(backend, flags, contextGuard.context) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(ConfigureNfruContext(contextGuard.context, true, FFX_API_FG_DISPATCH_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY, 1) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(FakePrepare(contextGuard.context, 1, true) == FFX_API_RETURN_OK);

    backend.executeResult = FFX_ERROR_BACKEND_API_ERROR;
    UNIT_TEST_CHECK(FakeDispatch(contextGuard.context, 1) == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
    backend.executeResult = FFX_OK;
    UNIT_TEST_CHECK(FakePrepare(contextGuard.context, 2, true) == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
    return true;
}

UNIT_TEST_CASE(nfru_provider_fake_backend, emits_verbose_callback_records)
{
    std::vector<std::string> messages;
    struct MessageCaptureGuard
    {
        explicit MessageCaptureGuard(std::vector<std::string>* captured)
        {
            g_fakeNfruMessages = captured;
        }
        ~MessageCaptureGuard()
        {
            g_fakeNfruMessages = nullptr;
        }
    } messageCapture(&messages);

    const struct
    {
        uint32_t               backBufferFormat;
        FfxOpticalFlowGridSize opticalFlowGrid;
        bool                   managedColor;
        const char*            historyFormatName;
    } cases[] = {
        {FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM, FFX_OPTICAL_FLOW_GRID_SIZE_4X4, true, "R8G8B8A8_UNORM"},
        {FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM, FFX_OPTICAL_FLOW_GRID_SIZE_2X2, true, "B8G8R8A8_UNORM"},
        {FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM, FFX_OPTICAL_FLOW_GRID_SIZE_4X4, false, "R11G11B10_FLOAT"},
    };

    for (const auto& testCase : cases)
    {
        FakeNfruBackend backend;
        backend.capabilities.supportedOutputGridSizes = testCase.opticalFlowGrid;
        struct ContextGuard
        {
            ffxContext context = nullptr;
            ~ContextGuard()
            {
                DestroyContextIfNeeded(context);
            }
        } contextGuard;

        const uint32_t flags      = FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH | (testCase.managedColor ? FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR : 0);
        const uint32_t quietFlags = FFX_API_FG_DISPATCH_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
        const uint32_t debugFlags = quietFlags | FFX_API_FG_DISPATCH_FLAG_ENABLE_DEBUG_CHECKING;
        messages.clear();
        UNIT_TEST_CHECK(CreateFakeNfruContext(backend, flags, contextGuard.context, testCase.backBufferFormat) == FFX_API_RETURN_OK);
        UNIT_TEST_CHECK(HasFakeNfruMessage(messages, "event=context_create"));
        UNIT_TEST_CHECK(HasFakeNfruMessage(messages, (" format_id=" + std::to_string(testCase.backBufferFormat)).c_str()));
        const std::string grid = std::to_string(static_cast<unsigned>(testCase.opticalFlowGrid));
        UNIT_TEST_CHECK(HasFakeNfruMessage(messages, ("of_grid=" + grid + "x" + grid).c_str()));
        UNIT_TEST_CHECK(HasFakeNfruMessage(messages, "event=versions nfru_component_version="));
        UNIT_TEST_CHECK(!HasFakeNfruMessage(messages, "nfru_model_version"));
        UNIT_TEST_CHECK(!HasFakeNfruMessage(messages, "nfru_pipeline_version"));

        auto prepareDesc         = MakeFakePrepareDesc(1, true);
        prepareDesc.jitterOffset = {0.75f, -0.75f};
        prepareDesc.colorTm1 =
            MakeFakeApiResource(192, 192, FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        auto dispatchDesc                            = MakeFakeDispatchDesc(1);
        dispatchDesc.presentColor.description.format = testCase.backBufferFormat;
        dispatchDesc.outputs[0].description.format   = testCase.backBufferFormat;
        UNIT_TEST_CHECK(ConfigureNfruContext(contextGuard.context, true, quietFlags, 1) == FFX_API_RETURN_OK);
        messages.clear();
        UNIT_TEST_CHECK(ffxDispatch(&contextGuard.context, &prepareDesc.header) == FFX_API_RETURN_OK);
        UNIT_TEST_CHECK(ffxDispatch(&contextGuard.context, &dispatchDesc.header) == FFX_API_RETURN_OK);
        UNIT_TEST_CHECK(messages.empty());

        UNIT_TEST_CHECK(ConfigureNfruContext(contextGuard.context, true, debugFlags, 2) == FFX_API_RETURN_OK);
        messages.clear();
        prepareDesc.frameID  = 2;
        dispatchDesc.frameID = 2;
        UNIT_TEST_CHECK(ffxDispatch(&contextGuard.context, &prepareDesc.header) == FFX_API_RETURN_OK);
        UNIT_TEST_CHECK(ffxDispatch(&contextGuard.context, &dispatchDesc.header) == FFX_API_RETURN_OK);
        UNIT_TEST_CHECK(backend.executeCalls > 0);
        UNIT_TEST_CHECK(HasFakeNfruMessage(messages, "event=prepare_begin"));
        UNIT_TEST_CHECK(HasFakeNfruMessage(messages, "jitterOffset"));
        UNIT_TEST_CHECK(HasFakeNfruMessage(messages, "event=prepare_end"));
        UNIT_TEST_CHECK(HasFakeNfruMessage(messages, "event=dispatch_begin"));
        UNIT_TEST_CHECK(HasFakeNfruMessage(messages, "event=dispatch_end"));
        UNIT_TEST_CHECK(HasFakeNfruMessage(messages, (std::string("color=192x192/") + testCase.historyFormatName).c_str()));
        UNIT_TEST_CHECK(HasFakeNfruMessage(messages, testCase.managedColor ? "color_source=managed" : "color_source=application"));
        UNIT_TEST_CHECK(ffxDestroyContext(&contextGuard.context, nullptr) == FFX_API_RETURN_OK);
    }
    return true;
}

UNIT_TEST_CASE(nfru_provider_fake_backend, reports_fp32_fallback_in_context_diagnostics)
{
    std::vector<std::string> messages;
    struct MessageCaptureGuard
    {
        explicit MessageCaptureGuard(std::vector<std::string>* captured)
        {
            g_fakeNfruMessages = captured;
        }
        ~MessageCaptureGuard()
        {
            g_fakeNfruMessages = nullptr;
        }
    } messageCapture(&messages);

    FakeNfruBackend backend;
    backend.capabilities.fp16Supported = false;
    struct ContextGuard
    {
        ffxContext context = nullptr;
        ~ContextGuard()
        {
            DestroyContextIfNeeded(context);
        }
    } contextGuard;

    const uint32_t flags = FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR;
    UNIT_TEST_CHECK(CreateFakeNfruContext(backend, flags, contextGuard.context) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(HasFakeNfruMessage(messages, "precision=fp32"));
    UNIT_TEST_CHECK(HasFakeNfruMessage(messages, "fp16_fallback=required_features_unsupported"));
    UNIT_TEST_CHECK(ffxDestroyContext(&contextGuard.context, nullptr) == FFX_API_RETURN_OK);
    return true;
}

namespace
{
    // Project a view-space point (negative Z) to UV with a simplified perspective camera.
    // Inputs: point in view units, sample-position jitter in render pixels, and nonzero render dimensions.
    // Return UV = unjitteredUV - jitter / render; this geometric reference is independent of SDK cancellation constants.
    std::array<float, 2> ProjectJitteredPoint(const std::array<float, 3>& point, FfxFloatCoords2D jitter, FfxDimensions2D render)
    {
        // Apply sample-position jitter in perspective clip space before viewport conversion.
        const float clipW = -point[2];
        const float clipX = point[0] + (2.0f * jitter.x / render.width) * point[2];
        const float clipY = point[1] + (2.0f * jitter.y / render.height) * point[2];
        return {(clipX / clipW + 1.0f) * 0.5f, (clipY / clipW + 1.0f) * 0.5f};
    }

    // Host-only fixture: execute real component prepare/dispatch logic but replace GPU work with backend stubs.
    // staged captures the constants that would reach shaders; this fixture cannot validate shader execution.
    struct JitterBackend
    {
        std::unique_ptr<FfxFrameInterpolationContext> context = std::make_unique<FfxFrameInterpolationContext>();
        FfxFrameInterpolationPrepareDescription       prepare{};
        FrameInterpolationConstants                   staged{};
        uint32_t                                      registrations      = FFX_FRAMEINTERPOLATION_RESOURCE_IDENTIFIER_COUNT;
        FfxErrorCode                                  registrationResult = FFX_OK;

        // Build private component state from pixel dimensions and component flags, without allocating GPU resources.
        // render defines jitter units; mvDepth/display determine MV normalization and internal resolution lanes.
        JitterBackend(FfxDimensions2D render, FfxDimensions2D mvDepth, FfxDimensions2D display, uint32_t flags, FfxFiMessage messageCallback = nullptr)
        {
            // The opaque component context owns the private storage, as in the component API itself.
            auto& state                               = *reinterpret_cast<FfxArmFrameInterpolationContext_Private*>(context.get());
            state.contextDescription.maxRenderSize    = render;
            state.contextDescription.mvDepthSize      = mvDepth;
            state.contextDescription.displaySize      = display;
            state.contextDescription.flags            = flags;
            state.contextDescription.backBufferFormat = FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT;
            state.contextDescription.fpMessage        = messageCallback;
            state.resolutionPlan                      = ffxNfruDeriveResolutionPlan(display, mvDepth, FFX_FRAMEINTERPOLATION_DATA_GRAPH_ALIGNMENT);
            state.mvDepthLane                         = state.resolutionPlan.mvDepthLane;
            state.flowLane                            = state.resolutionPlan.flowLane;
            state.enableDataGraphFI                   = false;
            state.constants._RenderSize[0]            = static_cast<int32_t>(render.width);
            state.constants._RenderSize[1]            = static_cast<int32_t>(render.height);
            state.constants._DisplaySize[0]           = static_cast<int32_t>(display.width);
            state.constants._DisplaySize[1]           = static_cast<int32_t>(display.height);
            state.lastFrameViewProjection[0] = state.lastFrameViewProjection[5] = state.lastFrameViewProjection[10] = state.lastFrameViewProjection[15] = 1.0f;
            // Synthetic handles and minimal binding counts let dispatch schedule jobs without a real backend.
            for (uint32_t i = 0; i < FFX_FRAMEINTERPOLATION_RESOURCE_IDENTIFIER_COUNT; ++i)
            {
                state.srvResources[i].internalIndex = static_cast<int32_t>(i + 1);
                state.uavResources[i]               = state.srvResources[i];
            }
            state.pipelineDownsampleInpaintSeed.uavTextureCount = 1;
            state.pipelineDownsampleInpaintMip.srvTextureCount  = 1;
            state.pipelineDownsampleInpaintMip.uavTextureCount  = 1;

            auto& backend         = state.contextDescription.backendInterface;
            backend.scratchBuffer = this;
            // Map any input resource to a fresh synthetic output handle; no image contents are accessed.
            backend.fpRegisterResource = [](FfxInterface* interface, const FfxResource*, FfxUInt32, FfxResourceInternal* out) -> FfxErrorCode {
                auto& self = *static_cast<JitterBackend*>(interface->scratchBuffer);
                if (self.registrationResult != FFX_OK)
                    return self.registrationResult;
                out->internalIndex = static_cast<int32_t>(++self.registrations);
                return FFX_OK;
            };
            // Copy the input constant-buffer bytes into staged; reject unexpected layouts rather than misreading them.
            backend.fpStageConstantBufferDataFunc = [](FfxInterface* interface, void* data, FfxUInt32 size, FfxConstantBuffer*) -> FfxErrorCode {
                auto& self = *static_cast<JitterBackend*>(interface->scratchBuffer);
                if (size != sizeof(self.staged))
                    return FFX_ERROR_INVALID_ARGUMENT;
                std::memcpy(&self.staged, data, size);
                return FFX_OK;
            };
            // Accept job/command inputs without executing them or producing GPU outputs; only host state is under test.
            backend.fpScheduleGpuJob      = [](FfxInterface*, const FfxGpuJobDescription*) -> FfxErrorCode { return FFX_OK; };
            backend.fpExecuteGpuJobs      = [](FfxInterface*, FfxCommandList, FfxUInt32) -> FfxErrorCode { return FFX_OK; };
            backend.fpUnregisterResources = [](FfxInterface*, FfxCommandList, FfxUInt32) -> FfxErrorCode { return FFX_OK; };

            prepare.commandList            = this;  // Non-null placeholder; stub backend callbacks never dereference it.
            prepare.cameraNear             = 0.1f;
            prepare.cameraFar              = 1000.0f;
            prepare.cameraFovAngleVertical = 1.2f;
            prepare.motionVectorScale      = {1.0f, 1.0f};
            prepare.viewProjection[0] = prepare.viewProjection[5] = prepare.viewProjection[10] = prepare.viewProjection[15] = 1.0f;
            // Non-null resource placeholders satisfy host validation; historical depth uses the resolved internal lane.
            prepare.depth.resource              = this;
            prepare.depth.description.width     = mvDepth.width;
            prepare.depth.description.height    = mvDepth.height;
            prepare.motionVectors               = prepare.depth;
            prepare.depthTm1                    = prepare.depth;
            prepare.depthTm1.description.width  = state.mvDepthLane.width;
            prepare.depthTm1.description.height = state.mvDepthLane.height;
            prepare.depthTm1Next                = prepare.depthTm1;
            prepare.colorTm1.resource           = this;
            prepare.colorTm1.description.type   = FFX_RESOURCE_TYPE_TEXTURE2D;
            prepare.colorTm1.description.width  = display.width;
            prepare.colorTm1.description.height = display.height;
            prepare.colorTm1.description.format = state.contextDescription.backBufferFormat;
        }

        // Prepare frameID with sample jitter in render pixels and return the component status.
        // The real prepare path computes the delta against stored jitter, then updates that history.
        FfxErrorCode Prepare(uint64_t frameID, FfxFloatCoords2D jitter)
        {
            prepare.frameID      = frameID;
            prepare.jitterOffset = jitter;
            return ffxFrameInterpolationPrepare(context.get(), &prepare);
        }

        // Dispatch the prepared frameID, optionally requesting reset, and return the component status.
        // The staging callback exposes dispatch-time constants, including any reset/flag cancellation suppression.
        FfxErrorCode Dispatch(uint64_t frameID, bool reset = false, uint32_t flags = 0)
        {
            FfxFrameInterpolationDispatchDescription dispatch{};
            dispatch.commandList = this;  // Non-null placeholder; stub backend callbacks never dereference it.
            dispatch.frameID     = frameID;
            dispatch.reset       = reset;
            dispatch.flags       = flags;
            return ffxFrameInterpolationDispatch(context.get(), &dispatch);
        }
    };

}  // namespace

UNIT_TEST_CASE(nfru_api, infinite_depth_uses_near_plane)
{
    const float epsilon = std::numeric_limits<float>::epsilon();

    for (const bool inverted : {false, true})
    {
        const uint32_t flags = FFX_FG_CONTEXT_FLAG_ENABLE_DEPTH_INFINITE | (inverted ? FFX_FG_CONTEXT_FLAG_ENABLE_DEPTH_INVERTED : 0);
        JitterBackend  backend({128, 64}, {64, 32}, {256, 128}, flags);
        backend.prepare.cameraFar = -1.0f;

        UNIT_TEST_CHECK(backend.Prepare(1, {0, 0}) == FFX_OK);
        UNIT_TEST_CHECK(backend.Dispatch(1) == FFX_OK);

        const float expectedDepthC = inverted ? -epsilon : 1.0f + epsilon;
        const float expectedDepthE = inverted ? backend.prepare.cameraNear : -backend.prepare.cameraNear - epsilon;
        UNIT_TEST_CHECK(std::abs(backend.staged._DeviceToViewDepth[0] - expectedDepthC) < 1e-6f);
        UNIT_TEST_CHECK(std::abs(backend.staged._DeviceToViewDepth[1] - expectedDepthE) < 1e-6f);
    }

    return true;
}

UNIT_TEST_CASE(nfru_api, hdr_host_entry_points_preserve_exposure_on_validation_failure)
{
    std::vector<std::string> messages;
    FakeNfruMessageCapture   capture(messages);
    const uint32_t           flags = FFX_FG_CONTEXT_FLAG_ENABLE_HIGH_DYNAMIC_RANGE;
    JitterBackend            backend(
        {128, 64}, {64, 32}, {256, 128}, flags, [](FfxMsgType type, const char* message) { FakeNfruApiMessageSink(static_cast<uint32_t>(type), message); });
    backend.prepare.frameID = 1;
    FfxFrameInterpolationHdrPrepareDescription hdr{4.0f};
    UNIT_TEST_CHECK(ffxFrameInterpolationPrepareWithHdr(backend.context.get(), &backend.prepare, &hdr) == FFX_OK);
    hdr.exposure = 0.25f;
    UNIT_TEST_CHECK(backend.Dispatch(1) == FFX_OK);
    UNIT_TEST_CHECK(backend.staged.hdrExposure[0] == 4.0f && backend.staged.hdrExposure[1] == 0.25f);
    const FfxResource validHistory = backend.prepare.colorTm1;
    for (uint32_t invalid = 0; invalid < 3; ++invalid)
    {
        backend.prepare.colorTm1 = validHistory;
        if (invalid == 0)
            backend.prepare.colorTm1.description.type = FFX_RESOURCE_TYPE_BUFFER;
        else if (invalid == 1)
            backend.prepare.colorTm1.description.width = 255;
        else
            backend.prepare.colorTm1.description.format = FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
        const uint32_t registrations = backend.registrations;
        UNIT_TEST_CHECK(ffxFrameInterpolationPrepareWithHdr(backend.context.get(), &backend.prepare, &hdr) == FFX_ERROR_INVALID_ARGUMENT);
        UNIT_TEST_CHECK(backend.registrations == registrations);
    }
    backend.prepare.colorTm1 = validHistory;
    for (const float value : {std::numeric_limits<float>::quiet_NaN(),
                              std::numeric_limits<float>::infinity(),
                              -std::numeric_limits<float>::infinity(),
                              std::numeric_limits<float>::denorm_min(),
                              std::numeric_limits<float>::max()})
    {
        const uint32_t registrations = backend.registrations;
        hdr.exposure                 = value;
        UNIT_TEST_CHECK(ffxFrameInterpolationPrepareWithHdr(backend.context.get(), &backend.prepare, &hdr) == FFX_ERROR_INVALID_ARGUMENT);
        UNIT_TEST_CHECK(backend.registrations == registrations);
        UNIT_TEST_CHECK(backend.Dispatch(1) == FFX_OK);
        UNIT_TEST_CHECK(backend.staged.hdrExposure[0] == 4.0f);
    }

    backend.registrationResult = FFX_ERROR_BACKEND_API_ERROR;
    hdr.exposure               = 2.0f;
    UNIT_TEST_CHECK(ffxFrameInterpolationPrepareWithHdr(backend.context.get(), &backend.prepare, &hdr) == FFX_ERROR_BACKEND_API_ERROR);
    backend.registrationResult = FFX_OK;
    UNIT_TEST_CHECK(backend.Dispatch(1) == FFX_OK);
    UNIT_TEST_CHECK(backend.staged.hdrExposure[0] == 4.0f);

    for (const float value : {std::numeric_limits<float>::min(), 1.0f / std::numeric_limits<float>::min(), 3.0f})
    {
        hdr.exposure = value;
        UNIT_TEST_CHECK(ffxFrameInterpolationPrepareWithHdr(backend.context.get(), &backend.prepare, &hdr) == FFX_OK);
        UNIT_TEST_CHECK(backend.Dispatch(1) == FFX_OK);
        UNIT_TEST_CHECK(backend.staged.hdrExposure[0] == value);
        UNIT_TEST_CHECK(std::isfinite(backend.staged.hdrExposure[1]) && backend.staged.hdrExposure[1] >= std::numeric_limits<float>::min());
        UNIT_TEST_CHECK(static_cast<double>(backend.staged.hdrExposure[2]) * value <= 65504.0);
        const double mappedLimit = backend.staged.hdrExposure[3];
        UNIT_TEST_CHECK(mappedLimit / (1.0 - mappedLimit) <= 65504.0);
    }
    UNIT_TEST_CHECK(backend.Prepare(2, {0, 0}) == FFX_OK);
    UNIT_TEST_CHECK(backend.Dispatch(2) == FFX_OK);
    UNIT_TEST_CHECK(backend.staged.hdrExposure[0] == static_cast<float>(std::exp(2.0)));
    hdr.exposure = 0.0f;
    UNIT_TEST_CHECK(ffxFrameInterpolationPrepareWithHdr(backend.context.get(), &backend.prepare, &hdr) == FFX_OK);
    UNIT_TEST_CHECK(backend.Prepare(3, {0, 0}) == FFX_OK);
    UNIT_TEST_CHECK(std::count_if(messages.begin(), messages.end(), [](const std::string& message) {
                        return message.find("event=hdr_exposure_default") != std::string::npos;
                    }) == 1);

    JitterBackend sdr({128, 64}, {64, 32}, {256, 128}, 0);
    UNIT_TEST_CHECK(ffxFrameInterpolationPrepareWithHdr(sdr.context.get(), &sdr.prepare, &hdr) == FFX_ERROR_INVALID_ARGUMENT);
    UNIT_TEST_CHECK(sdr.Prepare(1, {0, 0}) == FFX_OK);
    UNIT_TEST_CHECK(sdr.Dispatch(1) == FFX_OK);
    UNIT_TEST_CHECK(sdr.staged.hdrExposure[0] == 1.0f && sdr.staged.hdrExposure[1] == 1.0f);

    auto                                    context = std::make_unique<FfxFrameInterpolationContext>();
    FfxFrameInterpolationContextDescription create{};
    create.backBufferFormat = FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    FfxFrameInterpolationHdrDescription config{FFX_FRAMEINTERPOLATION_COLOR_ENCODING_LINEAR, 0.0f};
    UNIT_TEST_CHECK(ffxFrameInterpolationContextCreateWithHdr(context.get(), &create, &config) == FFX_ERROR_INVALID_ARGUMENT);
    create.flags         = flags;
    config.colorEncoding = 1;
    UNIT_TEST_CHECK(ffxFrameInterpolationContextCreateWithHdr(context.get(), &create, &config) == FFX_ERROR_INVALID_ARGUMENT);
    config.colorEncoding    = FFX_FRAMEINTERPOLATION_COLOR_ENCODING_LINEAR;
    create.backBufferFormat = FFX_SURFACE_FORMAT_R11G11B10_FLOAT;
    UNIT_TEST_CHECK(ffxFrameInterpolationContextCreateWithHdr(context.get(), &create, &config) == FFX_ERROR_INVALID_ARGUMENT);
    UNIT_TEST_CHECK(ffxFrameInterpolationPrepareWithHdr(nullptr, &backend.prepare, &hdr) == FFX_ERROR_INVALID_POINTER);
    UNIT_TEST_CHECK(ffxFrameInterpolationPrepareWithHdr(backend.context.get(), nullptr, &hdr) == FFX_ERROR_INVALID_POINTER);
    return true;
}

// Parameterless host regression: recover unjittered backward UV motion using captured SDK constants.
// Return true only if all resolution, polarity, static/moving-point, and first-frame assertions pass.
UNIT_TEST_CASE(nfru_api, jitter_cancellation_projection_and_history)
{
    constexpr FfxDimensions2D      render{128, 64};
    constexpr FfxFloatCoords2D     previousJitter{-0.375f, 0.25f}, currentJitter{0.375f, -0.25f};
    constexpr std::array<float, 3> currentPoint{0.125f, -0.25f, -2.0f};
    // The first pair has jitter-only motion; the second also has genuine scene motion that must survive cancellation.
    const std::array<std::array<float, 3>, 2> previousPoints = {{currentPoint, {0.25f, -0.125f, -2.0f}}};
    // Change MV/depth resolution independently of render size to catch use of the wrong jitter denominator.
    for (const FfxDimensions2D mvDepth : {FfxDimensions2D{64, 32}, render, FfxDimensions2D{256, 128}})
    {
        for (const bool displayMotion : {false, true})
        {
            // target is the pixel space selected for MV decoding, not necessarily the render-pixel jitter space.
            const FfxDimensions2D display{512, 256};
            const FfxDimensions2D target = displayMotion ? display : mvDepth;
            const float           width = static_cast<float>(target.width), height = static_cast<float>(target.height);
            // Cover pixel/UV storage and axis sign conventions; cancellation itself must not acquire another sign.
            const std::array<FfxFloatCoords2D, 5> scales = {{{1, 1}, {width, height}, {-width, -height}, {width, -height}, {-1, 1}}};
            for (const auto scale : scales)
            {
                const uint32_t flags = FFX_FG_CONTEXT_FLAG_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION |
                                       (displayMotion ? FFX_FG_CONTEXT_FLAG_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS : 0);
                JitterBackend backend(render, mvDepth, display, flags);
                backend.prepare.motionVectorScale = scale;
                // Seed history on the reset frame; its cancellation is zero, but its jitter is needed by frame 2.
                UNIT_TEST_CHECK(backend.Prepare(1, previousJitter) == FFX_OK);
                UNIT_TEST_CHECK(backend.Dispatch(1) == FFX_OK);
                UNIT_TEST_CHECK(backend.staged._Reset && backend.staged._JitterCancellation[0] == 0 && backend.staged._JitterCancellation[1] == 0);
                UNIT_TEST_CHECK(backend.Prepare(2, currentJitter) == FFX_OK);
                UNIT_TEST_CHECK(backend.Dispatch(2) == FFX_OK);
                UNIT_TEST_CHECK(!backend.staged._Reset);
                for (const auto& previousPoint : previousPoints)
                {
                    // Jittered projections generate the input; zero-jitter projections supply the expected true motion.
                    const auto previous          = ProjectJitteredPoint(previousPoint, previousJitter, render);
                    const auto current           = ProjectJitteredPoint(currentPoint, currentJitter, render);
                    const auto referencePrevious = ProjectJitteredPoint(previousPoint, {0, 0}, render);
                    const auto referenceCurrent  = ProjectJitteredPoint(currentPoint, {0, 0}, render);
                    // Encode backward UV motion into stored units by inverting rawMotion * scale / target.
                    const float rawMotion[] = {(previous[0] - current[0]) * width / scale.x, (previous[1] - current[1]) * height / scale.y};
                    for (uint32_t axis = 0; axis < 2; ++axis)
                    {
                        // Use the SDK's captured scale and jitter delta, not independently reconstructed constants.
                        const float corrected = rawMotion[axis] * backend.staged._MotionVectorScale[axis] - backend.staged._JitterCancellation[axis];
                        UNIT_TEST_CHECK(std::abs(corrected - (referencePrevious[axis] - referenceCurrent[axis])) < 1e-7f);
                    }
                }
            }
        }
    }
    return true;
}

// Parameterless host regression: verify feature gating, reset suppression, and jitter-history recovery.
// Return true only if every transition preserves the existing component frame-ID contract.
UNIT_TEST_CASE(nfru_api, jitter_cancellation_reset_and_flag_contract)
{
    for (const bool enabled : {false, true})
    {
        JitterBackend backend({128, 64}, {64, 32}, {256, 128}, enabled ? FFX_FG_CONTEXT_FLAG_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION : 0);
        UNIT_TEST_CHECK(backend.Prepare(1, {-0.375f, 0.25f}) == FFX_OK);
        UNIT_TEST_CHECK(backend.Dispatch(1) == FFX_OK);
        UNIT_TEST_CHECK(backend.staged._Reset && backend.staged._JitterCancellation[0] == 0 && backend.staged._JitterCancellation[1] == 0);
        // The jitter delta is (+0.75, -0.5) render pixels, normalized by (128, 64), not MV/depth size (64, 32).
        UNIT_TEST_CHECK(backend.Prepare(2, {0.375f, -0.25f}) == FFX_OK);
        UNIT_TEST_CHECK(backend.Dispatch(2) == FFX_OK);
        UNIT_TEST_CHECK(!backend.staged._Reset);
        UNIT_TEST_CHECK(backend.staged._JitterCancellation[0] == (enabled ? 0.75f / 128 : 0));
        UNIT_TEST_CHECK(backend.staged._JitterCancellation[1] == (enabled ? -0.5f / 64 : 0));

        // Exercise explicit reset at 3, a gap from 4 to 7, and a decrease from 8 to 4.
        for (const uint64_t frame : {3u, 7u, 4u})
        {
            UNIT_TEST_CHECK(backend.Prepare(frame, {-0.375f, 0.25f}) == FFX_OK);
            UNIT_TEST_CHECK(backend.Dispatch(frame, frame == 3) == FFX_OK);
            UNIT_TEST_CHECK(backend.staged._Reset && backend.staged._JitterCancellation[0] == 0 && backend.staged._JitterCancellation[1] == 0);
            // A reset must suppress the current delta without losing the jitter needed by the next contiguous frame.
            UNIT_TEST_CHECK(backend.Prepare(frame + 1, {0.375f, -0.25f}) == FFX_OK);
            UNIT_TEST_CHECK(backend.Dispatch(frame + 1) == FFX_OK);
            UNIT_TEST_CHECK(!backend.staged._Reset);
            UNIT_TEST_CHECK(backend.staged._JitterCancellation[0] == (enabled ? 0.75f / 128 : 0));
            UNIT_TEST_CHECK(backend.staged._JitterCancellation[1] == (enabled ? -0.5f / 64 : 0));
        }
        // Repeat ID 5 with unchanged jitter: the existing component neither resets nor produces a jitter delta.
        // This preserves behavior, rather than recommending duplicate frame IDs to API callers.
        UNIT_TEST_CHECK(backend.Prepare(5, {0.375f, -0.25f}) == FFX_OK);
        UNIT_TEST_CHECK(backend.Dispatch(5) == FFX_OK);
        UNIT_TEST_CHECK(!backend.staged._Reset && backend.staged._JitterCancellation[0] == 0 && backend.staged._JitterCancellation[1] == 0);
    }
    return true;
}

UNIT_TEST_CASE(nfru_api, relative_similarity_threshold_validates_finite_values)
{
    struct Variant
    {
        const char* name;
        float       value;
        bool        shouldReject;
    };
    const std::array<Variant, 4> variants = {{
        {"NaN", std::numeric_limits<float>::quiet_NaN(), true},
        {"+infinity", std::numeric_limits<float>::infinity(), true},
        {"-infinity", -std::numeric_limits<float>::infinity(), true},
        {"finite-positive", 0.002f, false},
    }};

    std::string failures;
    for (const Variant& variant : variants)
    {
        JitterBackend backend({128, 64}, {64, 32}, {256, 128}, 0);
        backend.prepare.mvSimilarityRelativeThreshold = variant.value;
        const uint32_t     registrationsBefore        = backend.registrations;
        const FfxErrorCode result                     = backend.Prepare(1, {0, 0});
        if ((variant.shouldReject && result != FFX_ERROR_INVALID_ARGUMENT) || (!variant.shouldReject && result != FFX_OK))
        {
            failures += std::string(variant.name) + " returned the wrong status; ";
        }
        if (variant.shouldReject && result == FFX_ERROR_INVALID_ARGUMENT && backend.registrations != registrationsBefore)
        {
            failures += std::string(variant.name) + " registered resources before rejection; ";
        }
        if (!variant.shouldReject && result == FFX_OK && backend.registrations == registrationsBefore)
        {
            failures += std::string(variant.name) + " did not execute the valid prepare path; ";
        }
    }
    if (!failures.empty())
    {
        UNIT_TEST_FAIL(failures);
    }
    return true;
}

UNIT_TEST_CASE(nfru_api, create_destroy_with_flag_variants)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    const uint32_t variants[] = {
        0,
        FFX_API_FG_CONTEXT_FLAG_DISABLE_16BIT,
        FFX_API_FG_CONTEXT_FLAG_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION,
        FFX_API_FG_CONTEXT_FLAG_ENABLE_DEPTH_INVERTED | FFX_API_FG_CONTEXT_FLAG_ENABLE_HIGH_DYNAMIC_RANGE,
#if FRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES
        kFiComputeStages,
#endif
    };

    for (const uint32_t flags : variants)
    {
        std::string unavailableReason;
        if (!CheckNfruShaderCapabilities(vkContext, ResolveEffectiveNfruFlags(vkContext, flags), unavailableReason))
        {
            unit_test::MarkTestSkipped(unavailableReason);
            continue;
        }
        ffxContext context      = nullptr;
        const auto createResult = CreateNfruContext(
            vkContext,
            flags,
            256,
            256,
            128,
            128,
            context,
            {},
            (flags & FFX_API_FG_CONTEXT_FLAG_ENABLE_HIGH_DYNAMIC_RANGE) ? FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT : FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM,
            FakeNfruApiMessageSink);
        if (createResult == FFX_API_RETURN_ERROR_RUNTIME_ERROR)
        {
            unit_test::vk::DestroyVulkanContext(vkContext);
            UNIT_TEST_FAIL("NFRU context creation is unsupported on this Vulkan device/runtime.");
        }
        UNIT_TEST_CHECK(createResult == FFX_API_RETURN_OK);
#if !FRAMEINTERPOLATION_ENABLE_DEBUG_VIEW
        const auto     warningCount   = g_debugViewWarningCount;
        const auto     severityErrors = g_debugViewWarningSeverityErrors;
        const uint32_t drawFlags      = FFX_API_FG_DISPATCH_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY | FFX_API_FG_DISPATCH_FLAG_DRAW_DEBUG_VIEW;
        UNIT_TEST_CHECK(ConfigureNfruContext(context, true, drawFlags, 1) == FFX_API_RETURN_OK);
        UNIT_TEST_CHECK(ConfigureNfruContext(context, true, drawFlags, 2) == FFX_API_RETURN_OK);
        UNIT_TEST_CHECK(g_debugViewWarningCount == warningCount + 1 && g_debugViewWarningSeverityErrors == severityErrors);
#endif
        UNIT_TEST_CHECK(ffxDestroyContext(&context, nullptr) == FFX_API_RETURN_OK);
    }

    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

UNIT_TEST_CASE(nfru_api, default_frame_interpolation_path_requires_graphics_callback)
{
    FakeNfruBackend backend;
    backend.createPipelineResult = FFX_ERROR_BACKEND_API_ERROR;

    auto description                                      = FfxFrameInterpolationContextDescription{};
    description.backendInterface                          = backend.MakeInterface();
    description.backendInterface.fpCreateGraphicsPipeline = nullptr;
    description.maxRenderSize                             = {96, 96};
    description.displaySize                               = {96, 96};
    description.opticalFlowSize                           = {24, 24};
    description.opticalFlowGridSize                       = FFX_OPTICAL_FLOW_GRID_SIZE_4X4;
    auto context                                          = std::make_unique<FfxFrameInterpolationContext>();

#if !FRAMEINTERPOLATION_ENABLE_DEBUG_VIEW
    description.flags = FFX_FG_CONTEXT_FLAG_DEBUG_VIEW_COMPUTE;
#endif
    UNIT_TEST_CHECK(ffxFrameInterpolationContextCreate(context.get(), &description) == FFX_ERROR_INCOMPLETE_INTERFACE);
    UNIT_TEST_CHECK(backend.createPipelineCalls == 0);

#if FRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES
    description.flags = FFX_FG_CONTEXT_FLAG_ALL_STAGES_COMPUTE;
    UNIT_TEST_CHECK(ffxFrameInterpolationContextCreate(context.get(), &description) == FFX_ERROR_BACKEND_API_ERROR);
    UNIT_TEST_CHECK(backend.createPipelineCalls > 0);
#else
    const auto initialContextId  = backend.nextEffectContextId;
    description.backendInterface = backend.MakeInterface();
    description.flags            = FFX_FG_CONTEXT_FLAG_WARP_COMPUTE;
    UNIT_TEST_CHECK(ffxFrameInterpolationContextCreate(context.get(), &description) == FFX_ERROR_INVALID_ARGUMENT);
    UNIT_TEST_CHECK(backend.nextEffectContextId == initialContextId && backend.createResourceCalls == 0 && backend.createPipelineCalls == 0);
#endif
    return true;
}

UNIT_TEST_CASE(nfru_api, fragment_atomic_paths_require_device_support)
{
    FakeNfruBackend backend;
    backend.capabilities.fragmentStoresAndAtomicsSupported = false;

    FfxFrameInterpolationContextDescription description{};
    description.backendInterface    = backend.MakeInterface();
    description.maxRenderSize       = {96, 96};
    description.displaySize         = {96, 96};
    description.opticalFlowSize     = {24, 24};
    description.opticalFlowGridSize = FFX_OPTICAL_FLOW_GRID_SIZE_4X4;
    auto context                    = std::make_unique<FfxFrameInterpolationContext>();

    UNIT_TEST_CHECK(ffxFrameInterpolationContextCreate(context.get(), &description) == FFX_ERROR_INVALID_ARGUMENT);
    UNIT_TEST_CHECK(backend.createPipelineCalls == 0);

#if FRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES
    description.flags = FFX_FG_CONTEXT_FLAG_WARP_COMPUTE | FFX_FG_CONTEXT_FLAG_PRE_PROCESS_COMPUTE;
    UNIT_TEST_CHECK(ffxFrameInterpolationContextCreate(context.get(), &description) == FFX_OK);
    UNIT_TEST_CHECK(backend.createPipelineCalls > 0);
    UNIT_TEST_CHECK(ffxFrameInterpolationContextDestroy(context.get()) == FFX_OK);
#endif
    return true;
}

UNIT_TEST_CASE(nfru_api, optical_flow_motion_hints_default_to_fragment_callback)
{
    FakeNfruBackend                  backend;
    FfxOpticalFlowContextDescription description{};
    description.backendInterface                          = backend.MakeInterface();
    description.backendInterface.fpCreateGraphicsPipeline = nullptr;
    description.flags                                     = FFX_OPTICALFLOW_ENABLE_MV_HINTS;
    auto context                                          = std::make_unique<FfxOpticalFlowContext>();

    UNIT_TEST_CHECK(ffxOpticalFlowContextCreate(context.get(), &description) == FFX_ERROR_INCOMPLETE_INTERFACE);
    UNIT_TEST_CHECK(backend.createPipelineCalls == 0);
#if !OPTICALFLOW_ENABLE_COMPUTE_JOB_STAGES
    const auto initialContextId  = backend.nextEffectContextId;
    description.backendInterface = backend.MakeInterface();
    description.resolution       = {96, 96};
    description.maxRenderSize    = {96, 96};
    description.gridSize         = FFX_OPTICAL_FLOW_GRID_SIZE_4X4;
    const uint32_t computeHints  = FFX_OPTICALFLOW_ENABLE_MV_HINTS_COMPUTE;
    for (const uint32_t flags : {computeHints, FFX_OPTICALFLOW_ENABLE_MV_HINTS | computeHints})
    {
        description.flags = flags;
        UNIT_TEST_CHECK(ffxOpticalFlowContextCreate(context.get(), &description) == FFX_ERROR_INVALID_ARGUMENT);
    }
    UNIT_TEST_CHECK(backend.nextEffectContextId == initialContextId && backend.createResourceCalls == 0 && backend.createPipelineCalls == 0);
#endif
    return true;
}

#if OPTICALFLOW_ENABLE_COMPUTE_JOB_STAGES
UNIT_TEST_CASE(nfru_api, optical_flow_compute_motion_hints_require_compute_callback)
{
    FakeNfruBackend backend;
    backend.createBackendContextResult = FFX_ERROR_BACKEND_API_ERROR;
    FfxOpticalFlowContextDescription description{};
    description.backendInterface                         = backend.MakeInterface();
    description.backendInterface.fpCreateComputePipeline = nullptr;
    description.flags                                    = FFX_OPTICALFLOW_ENABLE_MV_HINTS | FFX_OPTICALFLOW_ENABLE_MV_HINTS_COMPUTE;
    auto context                                         = std::make_unique<FfxOpticalFlowContext>();

    UNIT_TEST_CHECK(ffxOpticalFlowContextCreate(context.get(), &description) == FFX_ERROR_INCOMPLETE_INTERFACE);
    UNIT_TEST_CHECK(backend.createPipelineCalls == 0);
    return true;
}

UNIT_TEST_CASE(nfru_api, optical_flow_compute_motion_hints_use_compute_callback)
{
    FakeNfruBackend                  backend;
    FfxOpticalFlowContextDescription description{};
    description.backendInterface                          = backend.MakeInterface();
    description.backendInterface.fpCreateGraphicsPipeline = nullptr;
    description.flags                                     = FFX_OPTICALFLOW_ENABLE_MV_HINTS | FFX_OPTICALFLOW_ENABLE_MV_HINTS_COMPUTE;
    description.resolution                                = {96, 96};
    description.maxRenderSize                             = {96, 96};
    description.gridSize                                  = FFX_OPTICAL_FLOW_GRID_SIZE_4X4;
    auto context                                          = std::make_unique<FfxOpticalFlowContext>();

    const FfxErrorCode createResult = ffxOpticalFlowContextCreate(context.get(), &description);
    if (createResult != FFX_OK)
    {
        UNIT_TEST_FAIL("optical-flow context creation failed with the compute callback");
    }
    const bool         computePipelineCreated     = backend.createComputePipelineCalls > 0;
    const bool         graphicsPipelineWasSkipped = backend.createGraphicsPipelineCalls == 0;
    const bool         opticalFlowPipelineCreated = backend.createOpticalFlowPipelineCalls > 0;
    const FfxErrorCode destroyResult              = ffxOpticalFlowContextDestroy(context.get());
    UNIT_TEST_CHECK(computePipelineCreated);
    UNIT_TEST_CHECK(graphicsPipelineWasSkipped);
    UNIT_TEST_CHECK(opticalFlowPipelineCreated);
    UNIT_TEST_CHECK(destroyResult == FFX_OK);
    return true;
}
#endif

UNIT_TEST_CASE(nfru_api, optical_flow_rejects_partial_mv_depth_size)
{
    FakeNfruBackend                  backend;
    FfxOpticalFlowContextDescription description{};
    description.backendInterface = backend.MakeInterface();
    description.resolution       = {96, 96};
    description.maxRenderSize    = {96, 96};
    description.mvDepthSize      = {0, 48};
    description.gridSize         = FFX_OPTICAL_FLOW_GRID_SIZE_4X4;
    auto context                 = std::make_unique<FfxOpticalFlowContext>();

    UNIT_TEST_CHECK(ffxOpticalFlowContextCreate(context.get(), &description) == FFX_ERROR_INVALID_ARGUMENT);
    return true;
}

UNIT_TEST_CASE(nfru_api, optical_flow_rejects_unrepresentable_mv_depth_size)
{
    FakeNfruBackend                  backend;
    constexpr uint32_t               firstUnrepresentableDimension = static_cast<uint32_t>(std::numeric_limits<int32_t>::max()) + 1u;
    FfxOpticalFlowContextDescription description{};
    description.backendInterface = backend.MakeInterface();
    description.resolution       = {96, 96};
    description.maxRenderSize    = {96, 96};
    description.mvDepthSize      = {firstUnrepresentableDimension, firstUnrepresentableDimension};
    description.gridSize         = FFX_OPTICAL_FLOW_GRID_SIZE_4X4;
    auto context                 = std::make_unique<FfxOpticalFlowContext>();

    UNIT_TEST_CHECK(ffxOpticalFlowContextCreate(context.get(), &description) == FFX_ERROR_INVALID_ARGUMENT);
    return true;
}

UNIT_TEST_CASE(nfru_api, optical_flow_rejects_unrepresentable_derived_dimensions)
{
    struct Variant
    {
        const char*     name;
        FfxDimensions2D resolution;
        FfxDimensions2D maxRenderSize;
    };
    constexpr uint32_t           firstUnrepresentableShaderDimension = static_cast<uint32_t>(std::numeric_limits<int32_t>::max()) + 1u;
    const std::array<Variant, 5> variants                            = {{
        {"resolution width exceeds signed shader range", {firstUnrepresentableShaderDimension, 1}, {128, 540}},
        {"resolution height exceeds signed shader range", {96, firstUnrepresentableShaderDimension}, {96, 96}},
        {"maxRenderSize width exceeds signed shader range", {96, 96}, {firstUnrepresentableShaderDimension, 540}},
        {"maxRenderSize height exceeds signed shader range", {96, 96}, {128, firstUnrepresentableShaderDimension}},
        {"derived lane width exceeds uint32 range", {static_cast<uint32_t>(std::numeric_limits<int32_t>::max()), 1}, {128, 540}},
    }};

    for (const Variant& variant : variants)
    {
        FakeNfruBackend                  backend;
        FfxOpticalFlowContextDescription description{};
        description.backendInterface = backend.MakeInterface();
        description.resolution       = variant.resolution;
        description.maxRenderSize    = variant.maxRenderSize;
        description.gridSize         = FFX_OPTICAL_FLOW_GRID_SIZE_4X4;
        auto context                 = std::make_unique<FfxOpticalFlowContext>();

        const FfxErrorCode result = ffxOpticalFlowContextCreate(context.get(), &description);
        if (result != FFX_ERROR_INVALID_ARGUMENT)
        {
            UNIT_TEST_FAIL(std::string(variant.name) + " was not rejected");
        }
    }
    return true;
}

UNIT_TEST_CASE(nfru_api, optical_flow_shared_depth_history_uses_resolved_mv_depth_size)
{
    struct Variant
    {
        const char*     name;
        FfxDimensions2D mvDepthSize;
        FfxDimensions2D expectedLane;
    };
    const FfxDimensions2D        renderSize{1920, 1080};
    const FfxDimensions2D        displaySize{3840, 2160};
    const FfxDimensions2D        derivedLane = ffxNfruDeriveResolutionPlan(displaySize, renderSize, FFX_FRAMEINTERPOLATION_DATA_GRAPH_ALIGNMENT).mvDepthLane;
    const std::array<Variant, 2> variants    = {{
        {"explicit reduced lane", {960, 540}, {960, 540}},
        {"derived lane", {}, derivedLane},
    }};

    for (const Variant& variant : variants)
    {
        FakeNfruBackend                  backend;
        FfxOpticalFlowContextDescription description{};
        description.backendInterface = backend.MakeInterface();
        description.resolution       = displaySize;
        description.maxRenderSize    = renderSize;
        description.mvDepthSize      = variant.mvDepthSize;
        description.gridSize         = FFX_OPTICAL_FLOW_GRID_SIZE_4X4;
        auto context                 = std::make_unique<FfxOpticalFlowContext>();

        const FfxErrorCode createResult = ffxOpticalFlowContextCreate(context.get(), &description);
        if (createResult != FFX_OK)
        {
            UNIT_TEST_FAIL(std::string("optical-flow context creation failed for ") + variant.name);
        }

        FfxOpticalFlowSharedResourceDescriptions sharedResources{};
        const FfxErrorCode                       descriptionResult = ffxOpticalFlowGetSharedResourceDescriptions(context.get(), &sharedResources);
        const FfxErrorCode                       destroyResult     = ffxOpticalFlowContextDestroy(context.get());
        UNIT_TEST_CHECK(descriptionResult == FFX_OK);
        UNIT_TEST_CHECK(destroyResult == FFX_OK);
        UNIT_TEST_CHECK(sharedResources.depthTm1.resourceDescription.width == variant.expectedLane.width);
        UNIT_TEST_CHECK(sharedResources.depthTm1.resourceDescription.height == variant.expectedLane.height);
        UNIT_TEST_CHECK(sharedResources.depthTm1Next.resourceDescription.width == variant.expectedLane.width);
        UNIT_TEST_CHECK(sharedResources.depthTm1Next.resourceDescription.height == variant.expectedLane.height);
    }
    return true;
}

UNIT_TEST_CASE(nfru_api, optical_flow_hint_depth_resources_validate_input_and_history_sizes)
{
    struct Variant
    {
        const char*     name;
        FfxDimensions2D currentDepthSize;
        FfxDimensions2D previousDepthSize;
    };
    const std::array<Variant, 2> variants = {{
        {"current depth", {960, 544}, {960, 544}},
        {"previous depth", {1920, 1080}, {960, 540}},
    }};
    const FfxDimensions2D        inputSize{1920, 1080};
    const FfxDimensions2D        laneSize{960, 544};

    std::string failures;
    for (const Variant& variant : variants)
    {
        FakeNfruBackend                  backend;
        FfxOpticalFlowContextDescription description{};
        description.backendInterface = backend.MakeInterface();
        description.flags            = FFX_OPTICALFLOW_ENABLE_MV_HINTS | (OPTICALFLOW_ENABLE_COMPUTE_JOB_STAGES ? FFX_OPTICALFLOW_ENABLE_MV_HINTS_COMPUTE : 0u);
        description.resolution       = inputSize;
        description.maxRenderSize    = inputSize;
        description.mvDepthSize      = laneSize;
        description.backBufferFormat = FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
        description.gridSize         = FFX_OPTICAL_FLOW_GRID_SIZE_4X4;
        unit_test::vk::SetIdentityMatrix(description.initialViewProjection);
        auto               context      = std::make_unique<FfxOpticalFlowContext>();
        const FfxErrorCode createResult = ffxOpticalFlowContextCreateForFrameGenerationWithDepthInput(context.get(), &description, inputSize);
        if (createResult != FFX_OK)
        {
            UNIT_TEST_FAIL(std::string("optical-flow context creation failed: ") + std::to_string(createResult));
        }

        uintptr_t nextResourceHandle = 1;

        FfxOpticalFlowDispatchDescription dispatch{};
        dispatch.commandList = reinterpret_cast<FfxCommandList>(static_cast<uintptr_t>(1));
        dispatch.color       = MakeFakeOpticalFlowResource(nextResourceHandle, inputSize, FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, FFX_RESOURCE_USAGE_READ_ONLY);
        dispatch.depth = MakeFakeOpticalFlowResource(nextResourceHandle, variant.currentDepthSize, FFX_SURFACE_FORMAT_R32_FLOAT, FFX_RESOURCE_USAGE_READ_ONLY);
        dispatch.depthTm1 =
            MakeFakeOpticalFlowResource(nextResourceHandle, variant.previousDepthSize, FFX_SURFACE_FORMAT_R32_FLOAT, FFX_RESOURCE_USAGE_READ_ONLY);
        dispatch.colorTm1 = MakeFakeOpticalFlowResource(nextResourceHandle, inputSize, FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, FFX_RESOURCE_USAGE_READ_ONLY);
        dispatch.opticalFlowVector =
            MakeFakeOpticalFlowResource(nextResourceHandle, ffxOpticalFlowGetSize(context.get()), FFX_SURFACE_FORMAT_R16G16_FLOAT, FFX_RESOURCE_USAGE_UAV);
        unit_test::vk::SetIdentityMatrix(dispatch.viewProjection);
        const size_t       resourceCount  = backend.resources.size();
        const uint32_t     scheduleCalls  = backend.scheduleCalls;
        const FfxErrorCode dispatchResult = ffxOpticalFlowContextDispatch(context.get(), &dispatch);
        if (dispatchResult != FFX_ERROR_INVALID_ARGUMENT || backend.resources.size() != resourceCount || backend.scheduleCalls != scheduleCalls)
        {
            failures += std::string(variant.name) + " mismatch was not rejected before resource registration and GPU scheduling; ";
        }

        const FfxErrorCode destroyResult = ffxOpticalFlowContextDestroy(context.get());
        if (destroyResult != FFX_OK)
        {
            failures += std::string(variant.name) + " test context failed to destroy; ";
        }
    }
    if (!failures.empty())
    {
        UNIT_TEST_FAIL(failures);
    }
    return true;
}

UNIT_TEST_CASE(nfru_api, optical_flow_framegeneration_depth_input_and_history_lane_may_differ)
{
    struct Variant
    {
        const char*     name;
        FfxDimensions2D historySize;
    };
    const std::array<Variant, 2> variants = {{{"lane-sized history", {960, 544}}, {"input-sized history", {1920, 1080}}}};

    std::string failures;
    for (const Variant& variant : variants)
    {
        FakeNfruBackend                  backend;
        FfxOpticalFlowContextDescription description{};
        description.backendInterface = backend.MakeInterface();
        description.flags            = FFX_OPTICALFLOW_ENABLE_MV_HINTS | (OPTICALFLOW_ENABLE_COMPUTE_JOB_STAGES ? FFX_OPTICALFLOW_ENABLE_MV_HINTS_COMPUTE : 0u);
        description.resolution       = {1920, 1080};
        description.maxRenderSize    = {1920, 1080};
        description.mvDepthSize      = {960, 544};
        description.backBufferFormat = FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
        description.gridSize         = FFX_OPTICAL_FLOW_GRID_SIZE_4X4;
        unit_test::vk::SetIdentityMatrix(description.initialViewProjection);
        auto context = std::make_unique<FfxOpticalFlowContext>();

        const FfxErrorCode createResult = ffxOpticalFlowContextCreateForFrameGenerationWithDepthInput(context.get(), &description, {1920, 1080});
        if (createResult != FFX_OK)
        {
            UNIT_TEST_FAIL(std::string("frame-generation optical-flow context creation failed: ") + std::to_string(createResult));
        }

        uintptr_t                         nextResourceHandle = 1;
        FfxOpticalFlowDispatchDescription dispatch{};
        dispatch.commandList = reinterpret_cast<FfxCommandList>(static_cast<uintptr_t>(1));
        dispatch.color       = MakeFakeOpticalFlowResource(nextResourceHandle, {1920, 1080}, FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, FFX_RESOURCE_USAGE_READ_ONLY);
        dispatch.depth       = MakeFakeOpticalFlowResource(nextResourceHandle, {1920, 1080}, FFX_SURFACE_FORMAT_R32_FLOAT, FFX_RESOURCE_USAGE_READ_ONLY);
        dispatch.depthTm1    = MakeFakeOpticalFlowResource(nextResourceHandle, variant.historySize, FFX_SURFACE_FORMAT_R32_FLOAT, FFX_RESOURCE_USAGE_READ_ONLY);
        dispatch.colorTm1    = MakeFakeOpticalFlowResource(nextResourceHandle, {1920, 1080}, FFX_SURFACE_FORMAT_R8G8B8A8_UNORM, FFX_RESOURCE_USAGE_READ_ONLY);
        dispatch.opticalFlowVector =
            MakeFakeOpticalFlowResource(nextResourceHandle, ffxOpticalFlowGetSize(context.get()), FFX_SURFACE_FORMAT_R16G16_FLOAT, FFX_RESOURCE_USAGE_UAV);
        dispatch.reset = true;
        unit_test::vk::SetIdentityMatrix(dispatch.viewProjection);

        const size_t       resourceCount  = backend.resources.size();
        const uint32_t     scheduleCalls  = backend.scheduleCalls;
        const FfxErrorCode dispatchResult = ffxOpticalFlowContextDispatch(context.get(), &dispatch);
        if (dispatchResult != FFX_OK || backend.resources.size() <= resourceCount || backend.scheduleCalls <= scheduleCalls)
        {
            failures += std::string(variant.name) + " was not accepted and scheduled; ";
        }

        const FfxErrorCode destroyResult = ffxOpticalFlowContextDestroy(context.get());
        if (destroyResult != FFX_OK)
        {
            failures += std::string(variant.name) + " context failed to destroy; ";
        }
    }
    if (!failures.empty())
    {
        UNIT_TEST_FAIL(failures);
    }
    return true;
}

UNIT_TEST_CASE(nfru_api, rejected_context_creation_does_not_leak)
{
    struct Case
    {
        const char*                            name;
        ffxApiCreateContextDescFrameGeneration description;
        ffxReturnCode_t                        expectedResult;
    };
    const std::array<Case, 3> cases = {{
        {"invalid dimensions", MakeFgCreateDesc(0, 256, 128, 128, FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM), FFX_API_RETURN_ERROR_PARAMETER},
        {"unsupported format", MakeFgCreateDesc(256, 256, 128, 128, FFX_API_SURFACE_FORMAT_R32G32B32A32_FLOAT), FFX_API_RETURN_ERROR_PARAMETER},
        {"missing backend", MakeFgCreateDesc(256, 256, 128, 128, FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM), FFX_API_RETURN_ERROR},
    }};

    std::string failures;
    for (auto testCase : cases)
    {
#if !FRAMEINTERPOLATION_ENABLE_DEBUG_VIEW
        testCase.description.flags |= FFX_API_FG_CONTEXT_FLAG_DEBUG_VIEW_COMPUTE;
#endif
        TrackingAllocator tracker;
        auto              callbacks = tracker.Callbacks();
        ffxContext        context   = nullptr;
        const auto        result    = ffxCreateContext(&context, &testCase.description.header, &callbacks);
        if (result != testCase.expectedResult || context != nullptr || tracker.liveAllocations != 0)
        {
            if (!failures.empty())
            {
                failures += '\n';
            }
            failures += "- ";
            failures += testCase.name;
            failures += " did not preserve the failed-creation cleanup contract";
        }
    }

    struct StagedFailureCase
    {
        const char*     name;
        bool            duplicateBackend;
        bool            mixedVkAndTestBackend;
        size_t          failOnAllocation;
        FfxErrorCode    createBackendContextResult;
        FfxErrorCode    getDeviceCapabilitiesResult;
        bool            dataGraphOfSupported;
        uint32_t        failCreateResourceCall;
        uint32_t        failCreatePipelineCall;
        uint32_t        expectedSharedDestroyCalls;
        ffxReturnCode_t expectedResult;
    };
    // With MANAGE_PREVIOUS_DEPTH | MANAGE_PREVIOUS_COLOR (and MV hints disabled), resource creation order is:
    // 1: shared OPTICAL_FLOW_VECTOR
    // 2: shared DEPTH_TM1
    // 3: shared DEPTH_TM1_NEXT
    // 4: shared PREVIOUS_INTERPOLATION_SOURCE
    // 5: shared PREVIOUS_INTERPOLATION_SOURCE_BACKUP
    // 6+: internal frame-interpolation resources
    const std::array<StagedFailureCase, 12> stagedCases = {{
        {"duplicate test backend", true, false, 0, FFX_OK, FFX_OK, true, 0, 0, 0, FFX_API_RETURN_ERROR},
        {"mixed Vulkan and test backend", false, true, 0, FFX_OK, FFX_OK, true, 0, 0, 0, FFX_API_RETURN_ERROR},
        {"provider allocation failure", false, false, 1, FFX_OK, FFX_OK, true, 0, 0, 0, FFX_API_RETURN_ERROR_MEMORY},
        {"backend context failure",
         false,
         false,
         0,
         static_cast<FfxErrorCode>(FFX_ERROR_BACKEND_API_ERROR),
         FFX_OK,
         true,
         0,
         0,
         0,
         FFX_API_RETURN_ERROR_RUNTIME_ERROR},
        {"device capabilities failure",
         false,
         false,
         0,
         FFX_OK,
         static_cast<FfxErrorCode>(FFX_ERROR_BACKEND_API_ERROR),
         true,
         0,
         0,
         0,
         FFX_API_RETURN_ERROR_RUNTIME_ERROR},
        {"missing optical-flow capability", false, false, 0, FFX_OK, FFX_OK, false, 0, 0, 0, FFX_API_RETURN_ERROR_RUNTIME_ERROR},
        {"optical-flow pipeline failure", false, false, 0, FFX_OK, FFX_OK, true, 0, 1, 0, FFX_API_RETURN_ERROR_RUNTIME_ERROR},
        {"shared optical-flow resource failure", false, false, 0, FFX_OK, FFX_OK, true, 1, 0, 0, FFX_API_RETURN_ERROR_RUNTIME_ERROR},
        {"shared depth-history second resource failure", false, false, 0, FFX_OK, FFX_OK, true, 3, 0, 2, FFX_API_RETURN_ERROR_RUNTIME_ERROR},
        {"shared color-history second resource failure", false, false, 0, FFX_OK, FFX_OK, true, 5, 0, 4, FFX_API_RETURN_ERROR_RUNTIME_ERROR},
        {"frame-interpolation internal resource failure", false, false, 0, FFX_OK, FFX_OK, true, 6, 0, 5, FFX_API_RETURN_ERROR_RUNTIME_ERROR},
        {"frame-interpolation pipeline failure", false, false, 0, FFX_OK, FFX_OK, true, 0, 2, 5, FFX_API_RETURN_ERROR_RUNTIME_ERROR},
    }};

    for (const StagedFailureCase& testCase : stagedCases)
    {
        TrackingAllocator tracker;
        tracker.failOnAllocation = testCase.failOnAllocation;
        auto callbacks           = tracker.Callbacks();

        FakeNfruBackend backend;
        backend.createBackendContextResult        = testCase.createBackendContextResult;
        backend.getDeviceCapabilitiesResult       = testCase.getDeviceCapabilitiesResult;
        backend.capabilities.dataGraphOFSupported = testCase.dataGraphOfSupported;
        backend.failCreateResourceCall            = testCase.failCreateResourceCall;
        backend.failCreatePipelineCall            = testCase.failCreatePipelineCall;

        auto                   backendDesc          = backend.MakeBackendDesc();
        auto                   duplicateBackendDesc = backend.MakeBackendDesc();
        ffxCreateBackendVKDesc vkBackendDesc{};
        vkBackendDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
        if (testCase.duplicateBackend)
        {
            backendDesc.header.pNext = &duplicateBackendDesc.header;
        }
        else if (testCase.mixedVkAndTestBackend)
        {
            backendDesc.header.pNext = &vkBackendDesc.header;
        }

        auto createDesc         = MakeFgCreateDesc(192, 192, 96, 96, FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM);
        createDesc.header.pNext = reinterpret_cast<ffxApiHeader*>(&backendDesc.header);
        createDesc.flags        = FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR;
        ffxContext context      = reinterpret_cast<ffxContext>(static_cast<uintptr_t>(0x1));

        const auto result = ffxCreateContext(&context, &createDesc.header, &callbacks);
        if (result != testCase.expectedResult || context != nullptr || tracker.liveAllocations != 0 || backend.activeBackendContexts != 0 ||
            backend.activeResources != 0 || backend.activePipelines != 0 || backend.sharedDestroyResourceCalls != testCase.expectedSharedDestroyCalls)
        {
            if (!failures.empty())
            {
                failures += '\n';
            }
            failures += "- ";
            failures += testCase.name;
            failures += " did not preserve the failed-creation cleanup contract";
        }
    }

    if (!failures.empty())
    {
        std::string message = "Failed-creation cleanup cases failed:";
        message += '\n';
        message += failures;
        UNIT_TEST_FAIL(message);
    }

#if !FRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES || !OPTICALFLOW_ENABLE_COMPUTE_JOB_STAGES
    const uint32_t omittedStages[] = {
#if !FRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES
        FFX_API_FG_CONTEXT_FLAG_WARP_COMPUTE,
        FFX_API_FG_CONTEXT_FLAG_ALL_STAGES_COMPUTE,
#if FRAMEINTERPOLATION_ENABLE_DEBUG_VIEW
        FFX_API_FG_CONTEXT_FLAG_DEBUG_VIEW_COMPUTE,
#endif
#endif
#if !OPTICALFLOW_ENABLE_COMPUTE_JOB_STAGES
        FFX_API_FG_CONTEXT_FLAG_MV_HINTS_COMPUTE,
        FFX_API_FG_CONTEXT_FLAG_ENABLE_MV_HINTS | FFX_API_FG_CONTEXT_FLAG_MV_HINTS_COMPUTE,
#endif
    };
    FakeNfruBackend backend;
    const auto      initialContextId = backend.nextEffectContextId;
    auto            backendDesc      = backend.MakeBackendDesc();
    auto            description      = MakeFgCreateDesc(192, 192, 96, 96, FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM);
    description.header.pNext         = &backendDesc.header;
    TrackingAllocator tracker;
    const auto        callbacks = tracker.Callbacks();
    for (const uint32_t flags : omittedStages)
    {
        description.flags  = flags;
        ffxContext context = nullptr;
        UNIT_TEST_CHECK(ffxCreateContext(&context, &description.header, &callbacks) == FFX_API_RETURN_ERROR_PARAMETER);
        UNIT_TEST_CHECK(context == nullptr && tracker.totalAllocations == 0);
    }
    UNIT_TEST_CHECK(backend.nextEffectContextId == initialContextId && backend.createResourceCalls == 0 && backend.createPipelineCalls == 0);
#endif
    return true;
}

namespace
{
    struct SwapchainCreateTestState
    {
        FfxErrorCode getFunctionsResult = FFX_OK;
        FfxErrorCode replaceResult      = FFX_OK;
        bool         clearOnReplaceFail = false;
        uint32_t     getFunctionsCalls  = 0;
        uint32_t     replaceCalls       = 0;
        uint32_t     destroyCalls       = 0;
    };

    SwapchainCreateTestState* g_swapchainCreateTestState = nullptr;

    VKAPI_ATTR void VKAPI_CALL DestroyTestSwapchain(VkDevice, VkSwapchainKHR, const VkAllocationCallbacks*)
    {
        ++g_swapchainCreateTestState->destroyCalls;
    }

    FfxErrorCode GetTestReplacementFunctions(FfxDevice, FfxSwapchainReplacementFunctions* functions)
    {
        ++g_swapchainCreateTestState->getFunctionsCalls;
        if (g_swapchainCreateTestState->getFunctionsResult != FFX_OK)
        {
            return g_swapchainCreateTestState->getFunctionsResult;
        }
        *functions                     = {};
        functions->destroySwapchainKHR = DestroyTestSwapchain;
        return FFX_OK;
    }

    FfxErrorCode ReplaceTestSwapchain(FfxCommandQueue, FfxSwapchain& swapchain, const VkSwapchainCreateInfoKHR*, const VkFrameInterpolationInfoFFX*)
    {
        ++g_swapchainCreateTestState->replaceCalls;
        if (g_swapchainCreateTestState->replaceResult != FFX_OK)
        {
            if (g_swapchainCreateTestState->clearOnReplaceFail)
            {
                swapchain = nullptr;
            }
            return g_swapchainCreateTestState->replaceResult;
        }
        swapchain = reinterpret_cast<FfxSwapchain>(static_cast<uintptr_t>(0x2));
        return FFX_OK;
    }
}  // namespace

UNIT_TEST_CASE(nfru_api, frame_generation_swapchain_creation_is_transactional)
{
    TrackingAllocator tracker;
    auto              callbacks = tracker.Callbacks();

    VkSwapchainKHR                                 swapchain = reinterpret_cast<VkSwapchainKHR>(static_cast<uintptr_t>(0x1));
    ffxCreateContextDescFrameGenerationSwapChainVK description{};
    description.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK;
    description.swapchain   = nullptr;

    ffxContext context = reinterpret_cast<ffxContext>(static_cast<uintptr_t>(0x1));
    UNIT_TEST_CHECK(ffxCreateContext(&context, &description.header, &callbacks) == FFX_API_RETURN_ERROR_PARAMETER);
    UNIT_TEST_CHECK(context == nullptr && tracker.liveAllocations == 0);

    description.swapchain = &swapchain;
    UNIT_TEST_CHECK(ffxCreateContext(&context, &description.header, &callbacks) == FFX_API_RETURN_ERROR_PARAMETER);
    UNIT_TEST_CHECK(context == nullptr && tracker.liveAllocations == 0);

    ffxCreateBackendVKDesc backendDesc{};
    backendDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    ffxCreateBackendVKDesc duplicateBackendDesc{};
    duplicateBackendDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    backendDesc.header.pNext         = &duplicateBackendDesc.header;
    description.header.pNext         = &backendDesc.header;
    UNIT_TEST_CHECK(ffxCreateContext(&context, &description.header, &callbacks) == FFX_API_RETURN_ERROR);
    UNIT_TEST_CHECK(context == nullptr && tracker.liveAllocations == 0);

    ffxCreateBackendTestDesc testBackendDesc{};
    testBackendDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_TEST;
    backendDesc.header.pNext    = &testBackendDesc.header;
    UNIT_TEST_CHECK(ffxCreateContext(&context, &description.header, &callbacks) == FFX_API_RETURN_ERROR);
    UNIT_TEST_CHECK(context == nullptr && tracker.liveAllocations == 0);
    description.header.pNext = nullptr;

    SwapchainCreateTestState operationState{};
    g_swapchainCreateTestState = &operationState;
    struct StateResetGuard
    {
        ~StateResetGuard()
        {
            g_swapchainCreateTestState = nullptr;
        }
    } resetGuard;

    tracker.failOnAllocation = tracker.totalAllocations + 1;
    UNIT_TEST_CHECK(ffxCreateFrameGenerationSwapChainContextForTesting(&context, &description, &callbacks, GetTestReplacementFunctions, ReplaceTestSwapchain) ==
                    FFX_API_RETURN_ERROR_MEMORY);
    UNIT_TEST_CHECK(context == nullptr && tracker.liveAllocations == 0);
    UNIT_TEST_CHECK(operationState.getFunctionsCalls == 0 && operationState.replaceCalls == 0);
    tracker.failOnAllocation = 0;

    operationState.getFunctionsResult = FFX_ERROR_BACKEND_API_ERROR;
    UNIT_TEST_CHECK(ffxCreateFrameGenerationSwapChainContextForTesting(&context, &description, &callbacks, GetTestReplacementFunctions, ReplaceTestSwapchain) ==
                    FFX_API_RETURN_ERROR_RUNTIME_ERROR);
    UNIT_TEST_CHECK(context == nullptr && tracker.liveAllocations == 0);
    UNIT_TEST_CHECK(operationState.getFunctionsCalls == 1 && operationState.replaceCalls == 0);

    operationState.getFunctionsResult = FFX_OK;
    operationState.replaceResult      = FFX_ERROR_BACKEND_API_ERROR;
    UNIT_TEST_CHECK(ffxCreateFrameGenerationSwapChainContextForTesting(&context, &description, &callbacks, GetTestReplacementFunctions, ReplaceTestSwapchain) ==
                    FFX_API_RETURN_ERROR_RUNTIME_ERROR);
    UNIT_TEST_CHECK(context == nullptr && tracker.liveAllocations == 0);
    UNIT_TEST_CHECK(operationState.getFunctionsCalls == 2 && operationState.replaceCalls == 1);
    UNIT_TEST_CHECK(swapchain == reinterpret_cast<VkSwapchainKHR>(static_cast<uintptr_t>(0x1)));

    operationState.clearOnReplaceFail = true;
    UNIT_TEST_CHECK(ffxCreateFrameGenerationSwapChainContextForTesting(&context, &description, &callbacks, GetTestReplacementFunctions, ReplaceTestSwapchain) ==
                    FFX_API_RETURN_ERROR_RUNTIME_ERROR);
    UNIT_TEST_CHECK(context == nullptr && tracker.liveAllocations == 0);
    UNIT_TEST_CHECK(swapchain == VK_NULL_HANDLE);

    swapchain                         = reinterpret_cast<VkSwapchainKHR>(static_cast<uintptr_t>(0x1));
    operationState.clearOnReplaceFail = false;
    operationState.replaceResult      = FFX_OK;
    UNIT_TEST_CHECK(ffxCreateFrameGenerationSwapChainContextForTesting(&context, &description, &callbacks, GetTestReplacementFunctions, ReplaceTestSwapchain) ==
                    FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(context != nullptr && tracker.liveAllocations == 1);
    UNIT_TEST_CHECK(swapchain == reinterpret_cast<VkSwapchainKHR>(static_cast<uintptr_t>(0x2)));
    UNIT_TEST_CHECK(ffxDestroyContext(&context, &callbacks) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(context == nullptr && tracker.liveAllocations == 0);
    UNIT_TEST_CHECK(operationState.destroyCalls == 1);
    return true;
}

#if !FFX_CAPTURE_ENABLED
UNIT_TEST_CASE(nfru_api, capture_descriptors_rejected_when_capture_disabled)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    std::string unavailableReason;
    if (!CheckNfruShaderCapabilities(vkContext, ResolveEffectiveNfruFlags(vkContext, 0), unavailableReason))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_SKIP(unavailableReason);
    }

    ffxContext context      = nullptr;
    const auto createResult = CreateNfruContext(vkContext, 0, 256, 256, 128, 128, context);
    if (createResult == FFX_API_RETURN_ERROR_RUNTIME_ERROR)
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("NFRU context creation is unsupported on this Vulkan device/runtime.");
    }
    UNIT_TEST_CHECK(createResult == FFX_API_RETURN_OK);

    ffxApiConfigureDescCapture configure{};
    configure.header.type            = FFX_API_CONFIGURE_DESC_TYPE_CAPTURE;
    configure.operation              = FFX_API_CAPTURE_BEGIN;
    configure.outputDirectory        = "capture-disabled";
    configure.frameCount             = 1;
    configure.motionVectorUnormScale = 1.0f;
    UNIT_TEST_CHECK(ffxConfigure(&context, &configure.header) == FFX_API_RETURN_ERROR_PARAMETER);

    FfxApiCaptureStatus          status{};
    ffxApiQueryDescCaptureStatus query{};
    query.header.type = FFX_API_QUERY_DESC_TYPE_CAPTURESTATUS;
    query.pOutStatus  = &status;
    UNIT_TEST_CHECK(ffxQuery(&context, &query.header) == FFX_API_RETURN_ERROR_PARAMETER);

    UNIT_TEST_CHECK(ffxDestroyContext(&context, nullptr) == FFX_API_RETURN_OK);
    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}
#endif

UNIT_TEST_CASE(nfru_api, create_duplicate_backend_does_not_leak)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    auto duplicateBackendDesc = unit_test::vk::BuildBackendDesc(vkContext);
    auto backendDesc          = unit_test::vk::BuildBackendDesc(vkContext);
    backendDesc.header.pNext  = &duplicateBackendDesc.header;
    auto createDesc           = MakeFgCreateDesc(256, 256, 128, 128, FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM);
    createDesc.header.pNext   = &backendDesc.header;

    TrackingAllocator tracker;
    auto              callbacks    = tracker.Callbacks();
    ffxContext        context      = nullptr;
    const auto        createResult = ffxCreateContext(&context, &createDesc.header, &callbacks);
    if (context)
    {
        ffxDestroyContext(&context, &callbacks);
    }
    unit_test::vk::DestroyVulkanContext(vkContext);

    UNIT_TEST_CHECK(createResult == FFX_API_RETURN_ERROR);
    UNIT_TEST_CHECK(context == nullptr);
    UNIT_TEST_CHECK(tracker.liveAllocations == 0);
    return true;
}

UNIT_TEST_CASE(nfru_api, create_destroy_releases_tracked_allocations)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    VkDeviceContext deviceContext{};
    deviceContext.vkDevice              = vkContext.device;
    deviceContext.vkPhysicalDevice      = vkContext.physicalDevice;
    deviceContext.vkInstance            = vkContext.instance;
    deviceContext.vkDeviceProcAddr      = vkContext.getDeviceProcAddr;
    deviceContext.vkGetInstanceProcAddr = vkContext.getInstanceProcAddr;
    if (!InitVulkanWrapper(deviceContext))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("InitVulkanWrapper failed");
    }

    auto backendDesc        = unit_test::vk::BuildBackendDesc(vkContext);
    auto createDesc         = MakeFgCreateDesc(256, 256, 128, 128, FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM);
    createDesc.header.pNext = reinterpret_cast<ffxApiHeader*>(&backendDesc);
    createDesc.flags =
        ResolveEffectiveNfruFlags(vkContext, FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR, true);

    std::string unavailableReason;
    if (!CheckNfruShaderCapabilities(vkContext, createDesc.flags, unavailableReason))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_SKIP(unavailableReason);
    }

    TrackingAllocator tracker;
    auto              callbacks    = tracker.Callbacks();
    ffxContext        context      = nullptr;
    const auto        createResult = ffxCreateContext(&context, &createDesc.header, &callbacks);
    if (createResult == FFX_API_RETURN_ERROR_RUNTIME_ERROR)
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("NFRU context creation is unsupported on this Vulkan device/runtime.");
    }
    UNIT_TEST_CHECK(createResult == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(context != nullptr);
    UNIT_TEST_CHECK(tracker.liveAllocations > 0);
    UNIT_TEST_CHECK(ffxDestroyContext(&context, &callbacks) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(tracker.liveAllocations == 0);

    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

UNIT_TEST_CASE(nfru_api, configure_and_query_gpu_memory_usage)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    const uint32_t createFlags = FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR;
    std::string    unavailableReason;
    if (!CheckNfruShaderCapabilities(vkContext, ResolveEffectiveNfruFlags(vkContext, createFlags), unavailableReason))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_SKIP(unavailableReason);
    }

    ffxContext context = nullptr;
    const auto createResult =
        CreateNfruContext(vkContext, createFlags, 256, 256, 128, 128, context, {}, FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM, FakeNfruApiMessageSink);
    if (createResult == FFX_API_RETURN_ERROR_RUNTIME_ERROR)
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("NFRU context creation is unsupported on this Vulkan device/runtime.");
    }
    UNIT_TEST_CHECK(createResult == FFX_API_RETURN_OK);

#if !FRAMEINTERPOLATION_ENABLE_DEBUG_VIEW
    const auto                         warningCount   = g_debugViewWarningCount;
    const auto                         severityErrors = g_debugViewWarningSeverityErrors;
    ffxApiConfigureDescFrameGeneration debugConfigure{};
    debugConfigure.header.type            = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    debugConfigure.frameGenerationEnabled = true;
    debugConfigure.frameID                = 1;
    debugConfigure.flags                  = FFX_API_FG_DISPATCH_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY | FFX_API_FG_DISPATCH_FLAG_DRAW_DEBUG_VIEW;
    const auto requestedFlags             = debugConfigure.flags;
    UNIT_TEST_CHECK(ffxConfigure(&context, &debugConfigure.header) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(debugConfigure.flags == requestedFlags && g_debugViewWarningCount == warningCount + 1);
#endif
    UNIT_TEST_CHECK(ConfigureNfruContext(context, true, FFX_API_FG_DISPATCH_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY, 1) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(ConfigureNfruContext(context, false, FFX_API_FG_DISPATCH_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY, 2) == FFX_API_RETURN_OK);

#if !FRAMEINTERPOLATION_ENABLE_DEBUG_VIEW
    debugConfigure.frameID = 3;
    debugConfigure.flags |= FFX_API_FG_DISPATCH_FLAG_ENABLE_DEBUG_CHECKING;
    UNIT_TEST_CHECK(ffxConfigure(&context, &debugConfigure.header) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(g_debugViewWarningCount == warningCount + 1 && g_debugViewWarningSeverityErrors == severityErrors);

    for (uint32_t instance = 0; instance != 2; ++instance)
    {
        JitterBackend host({128, 64}, {64, 32}, {256, 128}, 0, FakeNfruHostMessageSink);
        const auto    hostWarnings = g_debugViewWarningCount;
        UNIT_TEST_CHECK(host.Prepare(1, {0, 0}) == FFX_OK);
        FfxFrameInterpolationDispatchDescription debugDispatch{};
        debugDispatch.commandList = &host;
        debugDispatch.frameID     = 1;
        debugDispatch.flags       = FFX_FRAMEINTERPOLATION_DISPATCH_DRAW_DEBUG_VIEW;
        UNIT_TEST_CHECK(ffxFrameInterpolationDispatch(host.context.get(), &debugDispatch) == FFX_OK);
        UNIT_TEST_CHECK(debugDispatch.flags == FFX_FRAMEINTERPOLATION_DISPATCH_DRAW_DEBUG_VIEW && g_debugViewWarningCount == hostWarnings + 1);
        UNIT_TEST_CHECK(ffxFrameInterpolationPrepare(host.context.get(), nullptr) == FFX_ERROR_INVALID_POINTER);
        UNIT_TEST_CHECK(host.Prepare(2, {0, 0}) == FFX_OK);
        UNIT_TEST_CHECK(host.Dispatch(2, false, FFX_FRAMEINTERPOLATION_DISPATCH_DRAW_DEBUG_VIEW) == FFX_OK);
        UNIT_TEST_CHECK(g_debugViewWarningCount == hostWarnings + 1 && g_debugViewWarningSeverityErrors == severityErrors);
    }
#endif

    FfxApiEffectMemoryUsage                         gpuMemoryUsage{};
    ffxApiQueryDescFrameGenerationGetGPUMemoryUsage query{};
    query.header.type                   = FFX_API_QUERY_DESC_TYPE_FG_GPU_MEMORY_USAGE;
    query.header.pNext                  = nullptr;
    query.gpuMemoryUsageFrameGeneration = &gpuMemoryUsage;
    UNIT_TEST_CHECK(ffxQuery(&context, &query.header) == FFX_API_RETURN_OK);

    UNIT_TEST_CHECK(ffxDestroyContext(&context, nullptr) == FFX_API_RETURN_OK);
    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

#ifdef FFX_ENABLE_CPU_HEAP_TRACKING
UNIT_TEST_CASE(nfru_api, query_cpu_heap_memory_usage)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    const uint32_t createFlags = FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR;
    std::string    unavailableReason;
    if (!CheckNfruShaderCapabilities(vkContext, ResolveEffectiveNfruFlags(vkContext, createFlags), unavailableReason))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_SKIP(unavailableReason);
    }

    ffxContext context      = nullptr;
    const auto createResult = CreateNfruContext(vkContext, createFlags, 256, 256, 128, 128, context);
    if (createResult == FFX_API_RETURN_ERROR_RUNTIME_ERROR)
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("NFRU context creation is unsupported on this Vulkan device/runtime.");
    }
    UNIT_TEST_CHECK(createResult == FFX_API_RETURN_OK);

    FfxApiEffectCpuMemoryUsage                      cpuMemoryUsage{};
    ffxApiQueryDescFrameGenerationGetCPUMemoryUsage query{};
    query.header.type                   = FFX_API_QUERY_DESC_TYPE_FG_CPU_MEMORY_USAGE;
    query.header.pNext                  = nullptr;
    query.cpuMemoryUsageFrameGeneration = &cpuMemoryUsage;
    UNIT_TEST_CHECK(ffxQuery(&context, &query.header) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(cpuMemoryUsage.currentUsageInBytes <= cpuMemoryUsage.peakUsageInBytes);

    UNIT_TEST_CHECK(ffxDestroyContext(&context, nullptr) == FFX_API_RETURN_OK);
    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}
#endif

static bool DispatchTriangleGeneration(FfxApiDimensions2D mvDepthSize               = {},
                                       uint32_t           extraFlags                = 0,
                                       bool               managePreviousDepth       = true,
                                       FfxApiDimensions2D displaySize               = {192, 192},
                                       FfxApiDimensions2D renderSize                = {96, 96},
                                       bool               depthHistoryUsesD32Format = false)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    const uint32_t kDisplayWidth          = displaySize.width;
    const uint32_t kDisplayHeight         = displaySize.height;
    const uint32_t kRenderWidth           = renderSize.width;
    const uint32_t kRenderHeight          = renderSize.height;
    const uint32_t kMvDepthWidth          = mvDepthSize.width ? mvDepthSize.width : kRenderWidth;
    const uint32_t kMvDepthHeight         = mvDepthSize.height ? mvDepthSize.height : kRenderHeight;
    const bool     postprocessUsesCompute = (extraFlags & FFX_API_FG_CONTEXT_FLAG_POSTPROCESS_COMPUTE) != 0;

    const uint32_t createFlags =
        (managePreviousDepth ? FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH : 0) | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR | extraFlags;

    std::string unavailableReason;
    if (!CheckNfruShaderCapabilities(vkContext, ResolveEffectiveNfruFlags(vkContext, createFlags), unavailableReason))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_SKIP(unavailableReason);
    }

    ffxContext  context = nullptr;
    std::string failureReason;
    if (CreateNfruContext(vkContext, createFlags, kDisplayWidth, kDisplayHeight, kRenderWidth, kRenderHeight, context, mvDepthSize) != FFX_API_RETURN_OK)
    {
        failureReason = "CreateNfruContext failed";
    }

    bool                 success = false;
    unit_test::vk::Image presentColor{};
    unit_test::vk::Image output{};
    unit_test::vk::Image depth{};
    unit_test::vk::Image motionVectors{};
    unit_test::vk::Image depthTm1{};
    unit_test::vk::Image colorTm1{};

    if (failureReason.empty())
    {
        do
        {
            uint32_t configureFlags = FFX_API_FG_DISPATCH_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
#if !FRAMEINTERPOLATION_ENABLE_DEBUG_VIEW
            configureFlags |= FFX_API_FG_DISPATCH_FLAG_DRAW_DEBUG_VIEW;
#endif
            if (ConfigureNfruContext(context, true, configureFlags, 1) != FFX_API_RETURN_OK)
            {
                failureReason = "ConfigureNfruContext failed";
                break;
            }

            if (!unit_test::vk::CreateImage2D(
                    vkContext,
                    kDisplayWidth,
                    kDisplayHeight,
                    VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    presentColor,
                    &errorMessage))
            {
                failureReason = "CreateImage2D(presentColor) failed: " + errorMessage;
                break;
            }
            const VkImageUsageFlags outputUsageFlags = unit_test::vk::GetOutputImageUsageFlags(postprocessUsesCompute);
            if (!unit_test::vk::CreateImage2D(vkContext, kDisplayWidth, kDisplayHeight, VK_FORMAT_R8G8B8A8_UNORM, outputUsageFlags, output, &errorMessage))
            {
                failureReason = "CreateImage2D(output) failed: " + errorMessage;
                break;
            }
            if (!unit_test::vk::CreateImage2D(vkContext,
                                              kMvDepthWidth,
                                              kMvDepthHeight,
                                              VK_FORMAT_R32_SFLOAT,
                                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                              depth,
                                              &errorMessage))
            {
                failureReason = "CreateImage2D(depth) failed: " + errorMessage;
                break;
            }
            if (!unit_test::vk::CreateImage2D(vkContext,
                                              kMvDepthWidth,
                                              kMvDepthHeight,
                                              VK_FORMAT_R16G16_SFLOAT,
                                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                              motionVectors,
                                              &errorMessage))
            {
                failureReason = "CreateImage2D(motionVectors) failed: " + errorMessage;
                break;
            }
            if (!unit_test::vk::CreateImage2D(vkContext,
                                              kMvDepthWidth,
                                              kMvDepthHeight,
                                              depthHistoryUsesD32Format ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R32_SFLOAT,
                                              depthHistoryUsesD32Format
                                                  ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                                                  : VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                              depthTm1,
                                              &errorMessage))
            {
                failureReason = "CreateImage2D(depthTm1) failed: " + errorMessage;
                break;
            }
            if (!unit_test::vk::CreateImage2D(
                    vkContext,
                    kRenderWidth,
                    kRenderHeight,
                    VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    colorTm1,
                    &errorMessage))
            {
                failureReason = "CreateImage2D(colorTm1) failed: " + errorMessage;
                break;
            }

            if (!unit_test::vk::RenderTriangle(vkContext, presentColor, &errorMessage))
            {
                failureReason = "RenderTriangle(presentColor) failed: " + errorMessage;
                break;
            }
            if (!unit_test::vk::RenderTriangle(vkContext, colorTm1, &errorMessage))
            {
                failureReason = "RenderTriangle(colorTm1) failed: " + errorMessage;
                break;
            }
            if (!unit_test::vk::ClearImage(vkContext, depth, {1.0f, 0.0f, 0.0f, 0.0f}, &errorMessage))
            {
                failureReason = "ClearImage(depth) failed: " + errorMessage;
                break;
            }
            if (!unit_test::vk::ClearImage(vkContext, depthTm1, {1.0f, 0.0f, 0.0f, 0.0f}, &errorMessage))
            {
                failureReason = "ClearImage(depthTm1) failed: " + errorMessage;
                break;
            }
            if (!unit_test::vk::ClearImage(vkContext, motionVectors, {0.0f, 0.0f, 0.0f, 0.0f}, &errorMessage))
            {
                failureReason = "ClearImage(motionVectors) failed: " + errorMessage;
                break;
            }
            if (!unit_test::vk::ClearImage(vkContext, output, {0.0f, 0.0f, 0.0f, 1.0f}, &errorMessage))
            {
                failureReason = "ClearImage(output) failed: " + errorMessage;
                break;
            }

            auto dispatchOneFrame = [&](const uint64_t frameId, const bool reset) -> bool {
                if (ConfigureNfruContext(context, true, FFX_API_FG_DISPATCH_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY, frameId) != FFX_API_RETURN_OK)
                {
                    failureReason = "ConfigureNfruContext failed";
                    return false;
                }

                VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
                if (!unit_test::vk::BeginCommandBuffer(vkContext, commandBuffer, &errorMessage))
                {
                    failureReason = "BeginCommandBuffer failed: " + errorMessage;
                    return false;
                }

                ffxApiDispatchDescFrameGenerationPrepare prepareDesc{};
                prepareDesc.header.type             = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE;
                prepareDesc.header.pNext            = nullptr;
                prepareDesc.frameID                 = frameId;
                prepareDesc.commandList             = commandBuffer;
                prepareDesc.jitterOffset            = {0.0f, 0.0f};
                prepareDesc.motionVectorScale       = {static_cast<float>(kMvDepthWidth), static_cast<float>(kMvDepthHeight)};
                prepareDesc.frameTimeDelta          = 16.6f;
                prepareDesc.cameraNear              = 0.1f;
                prepareDesc.cameraFar               = 1000.0f;
                prepareDesc.cameraFovAngleVertical  = 1.2f;
                prepareDesc.viewSpaceToMetersFactor = 1.0f;
                prepareDesc.depth                   = unit_test::vk::PrepareApiInputImageResource(commandBuffer, depth);
                prepareDesc.motionVectors           = unit_test::vk::PrepareApiInputImageResource(commandBuffer, motionVectors);
                prepareDesc.depthTm1                = unit_test::vk::PrepareApiInputImageResource(commandBuffer, depthTm1);
                prepareDesc.colorTm1                = unit_test::vk::PrepareApiInputImageResource(commandBuffer, colorTm1);
                unit_test::vk::SetIdentityMatrix(prepareDesc.viewProjection);

                ffxApiDispatchDescFrameGeneration frameGenerationDesc{};
                frameGenerationDesc.header.type        = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
                frameGenerationDesc.header.pNext       = nullptr;
                frameGenerationDesc.commandList        = commandBuffer;
                frameGenerationDesc.presentColor       = unit_test::vk::PrepareApiInputImageResource(commandBuffer, presentColor);
                frameGenerationDesc.outputs[0]         = unit_test::vk::PrepareApiOutputImageResource(commandBuffer, output, postprocessUsesCompute);
                frameGenerationDesc.numGeneratedFrames = 1;
                frameGenerationDesc.reset              = reset;
                frameGenerationDesc.frameID            = frameId;

                const auto prepareResult  = ffxDispatch(&context, &prepareDesc.header);
                const auto dispatchResult = ffxDispatch(&context, &frameGenerationDesc.header);
                const bool submitOk       = unit_test::vk::SubmitCommandBuffer(vkContext, commandBuffer, &errorMessage);
                if (prepareResult != FFX_API_RETURN_OK || dispatchResult != FFX_API_RETURN_OK || !submitOk)
                {
                    failureReason = "ffxDispatch(FrameGeneration) or command submission failed";
                    return false;
                }
                return true;
            };

            if (!dispatchOneFrame(1, true))
            {
                break;
            }
            if (!dispatchOneFrame(2, false) || !dispatchOneFrame(3, false))
            {
                break;
            }

            std::vector<uint8_t> outputRgba;
            if (!unit_test::vk::ReadbackColorImage(vkContext, output, outputRgba, &errorMessage))
            {
                failureReason = "ReadbackColorImage failed: " + errorMessage;
                break;
            }
            for (size_t i = 0; i + 3 < outputRgba.size(); i += 4)
            {
                const uint8_t red   = outputRgba[i + 0];
                const uint8_t green = outputRgba[i + 1];
                const uint8_t blue  = outputRgba[i + 2];
                if (red > 8 || green > 8 || blue > 8)
                {
                    success = true;
                    break;
                }
            }

            if (!success)
            {
                failureReason = "dispatch finished but output image remained at clear color";
            }
        } while (false);
    }

    unit_test::vk::DestroyImage(vkContext, colorTm1);
    unit_test::vk::DestroyImage(vkContext, depthTm1);
    unit_test::vk::DestroyImage(vkContext, motionVectors);
    unit_test::vk::DestroyImage(vkContext, depth);
    unit_test::vk::DestroyImage(vkContext, output);
    unit_test::vk::DestroyImage(vkContext, presentColor);
    DestroyContextIfNeeded(context);
    unit_test::vk::DestroyVulkanContext(vkContext);
    if (!success)
    {
        UNIT_TEST_FAIL(failureReason.empty() ? "NFRU dispatch test failed" : failureReason);
    }
    return true;
}

UNIT_TEST_CASE(nfru_api, dispatch_triangle_generation_changes_output_pixels)
{
    return DispatchTriangleGeneration();
}

UNIT_TEST_CASE(nfru_api, dispatch_equal_mv_depth_size)
{
    return DispatchTriangleGeneration({96, 96});
}

UNIT_TEST_CASE(nfru_api, dispatch_smaller_mv_depth_with_hints)
{
    return DispatchTriangleGeneration({48, 48}, FFX_API_FG_CONTEXT_FLAG_ENABLE_MV_HINTS);
}

UNIT_TEST_CASE(nfru_api, dispatch_smaller_mv_depth_with_external_history_fragment)
{
    return DispatchTriangleGeneration({48, 48}, FFX_API_FG_CONTEXT_FLAG_ENABLE_MV_HINTS, false);
}

#if FRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES || OPTICALFLOW_ENABLE_COMPUTE_JOB_STAGES
UNIT_TEST_CASE(nfru_api, dispatch_smaller_mv_depth_with_external_history_compute)
{
    constexpr uint32_t flags = FFX_API_FG_CONTEXT_FLAG_ENABLE_MV_HINTS |
                               (OPTICALFLOW_ENABLE_COMPUTE_JOB_STAGES ? FFX_API_FG_CONTEXT_FLAG_MV_HINTS_COMPUTE : 0u) |
                               (FRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES ? kFiComputeStages : 0u);
    return DispatchTriangleGeneration({48, 48}, flags, false);
}
#endif

UNIT_TEST_CASE(nfru_api, dispatch_external_d32_depth_history)
{
    return DispatchTriangleGeneration({}, 0, false, {192, 192}, {96, 96}, true);
}

UNIT_TEST_CASE(nfru_api, dispatch_capped_colour_with_pre_downsampled_mv_depth)
{
    // Keep the image narrow to exercise the 2160/1080/540 height thresholds cheaply under emulation.
    return DispatchTriangleGeneration({32, 540}, FFX_API_FG_CONTEXT_FLAG_ENABLE_MV_HINTS, true, {128, 2160}, {64, 1080});
}

UNIT_TEST_CASE(nfru_api, dispatch_capped_colour_with_render_sized_mv_depth)
{
    return DispatchTriangleGeneration({}, FFX_API_FG_CONTEXT_FLAG_ENABLE_MV_HINTS, true, {128, 2160}, {64, 1080});
}

namespace
{
    // Decode one readable four-byte VK_FORMAT_B10G11R11_UFLOAT_PACK32 texel into floating-point RGB (no alpha).
    // Exponent-31 encodings return NaN so comparison assertions reject both infinity and NaN inputs.
    std::array<float, 3> DecodeRgb11(const uint8_t* pixel)
    {
        uint32_t bits = 0;
        std::memcpy(&bits, pixel, sizeof(bits));
        std::array<float, 3> rgb{};
        for (uint32_t channel = 0; channel < 3; ++channel)
        {
            // R/G have 6 mantissa bits, B has 5; all have 5 exponent bits with bias 15.
            const uint32_t mantissaBits = channel == 2 ? 5 : 6;
            const uint32_t value        = (bits >> (channel * 11)) & ((1u << (mantissaBits + 5)) - 1);
            const uint32_t exponent     = value >> mantissaBits;
            const uint32_t mantissa     = value & ((1u << mantissaBits) - 1);
            // Subnormals have no implicit leading one and use exponent -14; normal values restore that leading bit.
            rgb[channel] = exponent == 31 ? std::numeric_limits<float>::quiet_NaN()
                                          : std::ldexp(static_cast<float>(mantissa + (exponent == 0 ? 0u : 1u << mantissaBits)),
                                                       (exponent == 0 ? -14 : static_cast<int>(exponent) - 15) - static_cast<int>(mantissaBits));
        }
        return rgb;
    }

    // Decode RGB from an eight-byte RGBA16F texel; reject non-finite encodings as in DecodeRgb11.
    std::array<float, 3> DecodeRgb16(const uint8_t* pixel)
    {
        std::array<float, 3> rgb{};
        for (size_t channel = 0; channel < rgb.size(); ++channel)
        {
            uint16_t bits = 0;
            std::memcpy(&bits, pixel + channel * sizeof(bits), sizeof(bits));
            const uint32_t exponent = (bits >> 10) & 31u;
            const uint32_t mantissa = bits & 1023u;
            const float    value =
                exponent == 31 ? std::numeric_limits<float>::quiet_NaN()
                               : std::ldexp(static_cast<float>(mantissa + (exponent == 0 ? 0u : 1024u)), exponent == 0 ? -24 : static_cast<int>(exponent) - 25);
            rgb[channel] = (bits & 0x8000u) != 0 ? -value : value;
        }
        return rgb;
    }

    // Own one real NFRU context and synthetic scene images while borrowing the Vulkan device.
    // Fixed colour/depth and uniform encoded MV isolate cancellation behavior, not full scene-rendering correctness.
    struct JitterGpuScene
    {
        unit_test::vk::VulkanContext& vk;
        ffxContext                    context = nullptr;
        unit_test::vk::Image          color{}, depth{}, motion{}, output{}, previousColor{}, previousDepth{};
        float                         deviceDepth       = 0.5f;  // Device-depth value, not linear distance; sky uses the far-plane endpoint.
        bool                          outputUsesCompute = false;
        std::string                   error;

        // Borrow device, which must outlive the scene; Initialize creates the owned GPU resources.
        explicit JitterGpuScene(unit_test::vk::VulkanContext& device)
            : vk(device)
        {
        }
        // Release context before its input/output images, including resources left by a partially failed Initialize.
        ~JitterGpuScene()
        {
            DestroyContextIfNeeded(context);
            for (auto* image : {&output, &motion, &depth, &color, &previousColor, &previousDepth})
                unit_test::vk::DestroyImage(vk, *image);
        }

        // Initialize a fresh scene from context flags and render/MV-depth/display pixel dimensions.
        // sky chooses far-plane depth instead of ordinary geometry; flags determine depth polarity and MV dimensions.
        // Return true with resources ready, or false with error populated; the destructor owns partial cleanup.
        bool Initialize(uint32_t flags, FfxDimensions2D render, FfxDimensions2D mvDepth, FfxDimensions2D display, bool sky)
        {
            outputUsesCompute = (flags & FFX_API_FG_CONTEXT_FLAG_POSTPROCESS_COMPUTE) != 0;
            const auto result = CreateNfruContext(vk,
                                                  flags,
                                                  display.width,
                                                  display.height,
                                                  render.width,
                                                  render.height,
                                                  context,
                                                  {mvDepth.width, mvDepth.height},
                                                  FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT);
            if (result != FFX_API_RETURN_OK)
            {
                error = "NFRU jitter context creation failed: " + std::to_string(result);
                return false;
            }
            constexpr VkImageUsageFlags sampledInputUsage  = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            constexpr VkImageUsageFlags renderedColorUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            constexpr VkImageUsageFlags colorReadbackUsage = renderedColorUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            const VkImageUsageFlags     outputUsage        = unit_test::vk::GetOutputImageUsageFlags(outputUsesCompute);
            // Display-resolution MV changes only motionSize; depth still uses mvDepth, and jitter still uses render.
            const FfxDimensions2D motionSize = (flags & FFX_API_FG_CONTEXT_FLAG_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS) ? display : mvDepth;
            if (!unit_test::vk::CreateImage2D(vk, display.width, display.height, VK_FORMAT_B10G11R11_UFLOAT_PACK32, colorReadbackUsage, color, &error) ||
                !unit_test::vk::CreateImage2D(vk, display.width, display.height, VK_FORMAT_B10G11R11_UFLOAT_PACK32, outputUsage, output, &error) ||
                !unit_test::vk::CreateImage2D(vk, mvDepth.width, mvDepth.height, VK_FORMAT_R32_SFLOAT, sampledInputUsage, depth, &error) ||
                !unit_test::vk::CreateImage2D(
                    vk, display.width, display.height, VK_FORMAT_B10G11R11_UFLOAT_PACK32, renderedColorUsage, previousColor, &error) ||
                !unit_test::vk::CreateImage2D(vk, mvDepth.width, mvDepth.height, VK_FORMAT_R32_SFLOAT, sampledInputUsage, previousDepth, &error) ||
                !unit_test::vk::CreateImage2D(vk, motionSize.width, motionSize.height, VK_FORMAT_R16G16_SFLOAT, sampledInputUsage, motion, &error))
                return false;
            // Far-plane depth exercises the shader's camera-motion fallback rather than game-MV cancellation.
            deviceDepth = sky ? ((flags & FFX_API_FG_CONTEXT_FLAG_ENABLE_DEPTH_INVERTED) ? 0.0f : 1.0f) : 0.5f;
            return unit_test::vk::RenderTriangle(vk, color, &error) && unit_test::vk::ClearImage(vk, depth, {deviceDepth, 0, 0, 0}, &error) &&
                   unit_test::vk::ClearImage(vk, output, {0, 0, 0, 0}, &error);
        }

        // Prepare and generate one frame using frameID, render-pixel jitter, and a uniform stored rawMotion vector.
        // scale converts stored MV to target pixels (display or MV/depth); reset requests history reset.
        // debug selects the 3x3 diagnostic view instead of normal output.
        // On success, return true and fill pixels with display-sized, four-byte packed-float texels, not RGBA8 channels.
        // On failure, return false with error populated; callers must not compare pixels.
        bool Dispatch(uint64_t              frameID,
                      FfxFloatCoords2D      jitter,
                      FfxFloatCoords2D      scale,
                      std::array<float, 2>  rawMotion,
                      bool                  reset,
                      bool                  debug,
                      std::vector<uint8_t>& pixels)
        {
            // OF clears external history on reset; it must not alias current-frame input.
            if (!unit_test::vk::RenderTriangle(vk, previousColor, &error) || !unit_test::vk::ClearImage(vk, previousDepth, {deviceDepth, 0, 0, 0}, &error) ||
                !unit_test::vk::ClearImage(vk, motion, {rawMotion[0], rawMotion[1], 0, 0}, &error))
                return false;
            // This offscreen fixture dispatches directly and has no swapchain context to notify.
            const uint32_t flags      = FFX_API_FG_DISPATCH_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY | (debug ? FFX_API_FG_DISPATCH_FLAG_DRAW_DEBUG_VIEW : 0);
            const auto     configured = ConfigureNfruContext(context, true, flags, frameID);
            if (configured != FFX_API_RETURN_OK)
            {
                error = "NFRU jitter configure failed: " + std::to_string(configured);
                return false;
            }
            VkCommandBuffer commands = VK_NULL_HANDLE;
            if (!unit_test::vk::BeginCommandBuffer(vk, commands, &error))
                return false;
            // Declare the real read/write layouts, including when the provider registers colour again after OF downsampling.
            ffxApiDispatchDescFrameGenerationPrepare prepare{};
            prepare.header.type             = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE;
            prepare.commandList             = commands;
            prepare.frameID                 = frameID;
            prepare.jitterOffset            = {jitter.x, jitter.y};
            prepare.motionVectorScale       = {scale.x, scale.y};
            prepare.frameTimeDelta          = 16.6f;
            prepare.cameraNear              = 0.1f;
            prepare.cameraFar               = 1000.0f;
            prepare.cameraFovAngleVertical  = 1.2f;
            prepare.viewSpaceToMetersFactor = 1.0f;
            prepare.depth                   = unit_test::vk::PrepareApiInputImageResource(commands, depth);
            prepare.motionVectors           = unit_test::vk::PrepareApiInputImageResource(commands, motion);
            prepare.depthTm1                = unit_test::vk::PrepareApiInputImageResource(commands, previousDepth);
            prepare.colorTm1                = unit_test::vk::PrepareApiInputImageResource(commands, previousColor);
            // Keep camera motion zero and unjittered; synthetic object motion comes only from the MV texture.
            unit_test::vk::SetIdentityMatrix(prepare.viewProjection);

            ffxApiDispatchDescFrameGeneration dispatch{};
            dispatch.header.type        = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
            dispatch.commandList        = commands;
            dispatch.frameID            = frameID;
            dispatch.reset              = reset;
            dispatch.presentColor       = unit_test::vk::PrepareApiInputImageResource(commands, color);
            dispatch.outputs[0]         = unit_test::vk::PrepareApiOutputImageResource(commands, output, outputUsesCompute);
            dispatch.numGeneratedFrames = 1;
            // Prepare and FI share a frame ID and command buffer; do not dispatch FI after a failed prepare.
            const auto prepared   = ffxDispatch(&context, &prepare.header);
            const auto dispatched = prepared == FFX_API_RETURN_OK ? ffxDispatch(&context, &dispatch.header) : prepared;
            if (dispatched != FFX_API_RETURN_OK)
            {
                vkFreeCommandBuffers(vk.device, vk.commandPool, 1, &commands);
                error = "NFRU jitter prepare/dispatch failed: " + std::to_string(dispatched);
                return false;
            }
            return unit_test::vk::SubmitCommandBuffer(vk, commands, &error) && unit_test::vk::ReadbackColorImage(vk, output, pixels, &error);
        }
    };

    // Compare unjittered-MV reference, corrected jittered MV, and uncorrected jittered MV on a real Vulkan device.
    // fragment selects the fragment pipeline; sky selects camera-motion fallback and requires all three runs to agree.
    // Return true only when all image/reset/negative-control assertions pass; failures are reported through the test framework.
    // Print maximum RGB errors in 1/255 units for each topology and normal/debug output mode.
    bool RunJitterGpuEquivalence(bool fragment, bool sky)
    {
        struct Device
        {
            unit_test::vk::VulkanContext context{};
            // Keep the device alive across scene runs and release it even when a test assertion returns early.
            ~Device()
            {
                unit_test::vk::DestroyVulkanContext(context);
            }
        } device;
        std::string error;
        if (!unit_test::vk::InitializeVulkanContext(device.context, &error))
            UNIT_TEST_FAIL(error);
        // Fragment warp writes a storage image with imageAtomicMax; ordinary framebuffer support alone is insufficient.
        if (fragment && !device.context.enabledFeatures.fragmentStoresAndAtomics)
        {
            UNIT_TEST_SKIP("fragmentStoresAndAtomics is unavailable; the NFRU fragment jitter path was not executed");
        }
        if (!fragment && !unit_test::vk::SupportsR11G11B10StorageImage(device.context))
        {
            UNIT_TEST_SKIP("R11G11B10 storage-image support is unavailable; the NFRU compute jitter path was not executed");
        }
        std::string unavailableReason;
        if (!CheckNfruShaderCapabilities(device.context, fragment ? 0u : FFX_API_FG_CONTEXT_FLAG_ALL_STAGES_COMPUTE, unavailableReason))
        {
            UNIT_TEST_SKIP(unavailableReason);
        }
        struct Variant
        {
            // render defines jitter units; mvDepth/display drive input sizes and the internal downsampling topology.
            FfxDimensions2D render, mvDepth, display;
            // Per-axis conversion from stored MV to target pixels, including sign; flags are context options.
            FfxFloatCoords2D scale;
            uint32_t         flags;
        };
        const uint32_t               managed  = FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR;
        const std::array<Variant, 3> variants = {{
            // No downsampling: pixel-unit MV with reversed Y, and caller-provided history.
            {{128, 64}, {128, 64}, {128, 64}, {1, -1}, 0},
            // Colour-only downsampling: display-sized UV MV with both axes reversed, inverted depth, managed history.
            {{128, 64},
             {64, 32},
             {256, 128},
             {-256, -128},
             managed | FFX_API_FG_CONTEXT_FLAG_ENABLE_DEPTH_INVERTED | FFX_API_FG_CONTEXT_FLAG_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS},
            // All-input downsampling: tall images cross resolution thresholds; UV MV reverses Y.
            {{64, 1024}, {64, 1024}, {128, 2048}, {64, -1024}, managed},
        }};
        // Render-pixel sample offsets for five consecutive frame IDs; both axes vary before and after explicit reset.
        const std::array<FfxFloatCoords2D, 5> jitters = {{{-0.375f, 0.25f}, {0.375f, -0.25f}, {-0.125f, 0.375f}, {0.375f, -0.125f}, {-0.25f, 0.25f}}};
        // Sky covers ordinary and inverted far-plane depth using the first two configurations.
        for (size_t variantIndex = 0; variantIndex < (sky ? 2u : variants.size()); ++variantIndex)
        {
            const auto& variant    = variants[variantIndex];
            const auto  resolution = ffxNfruDeriveResolutionPlan(variant.display, variant.mvDepth, FFX_FRAMEINTERPOLATION_DATA_GRAPH_ALIGNMENT);
            // Assert actual topology so future planner changes cannot silently remove the intended path coverage.
            UNIT_TEST_CHECK((variantIndex == 0 && resolution.noDownsample) || (variantIndex == 1 && resolution.needsColourDownsample) ||
                            (variantIndex == 2 && resolution.needsAllInputDownsample));
#if FRAMEINTERPOLATION_ENABLE_DEBUG_VIEW
            for (const bool debug : {false, true})
#else
            for (const bool debug : {false})
#endif
            {
                // Save each baseline frame separately; history and reset make frames non-interchangeable.
                std::array<std::vector<uint8_t>, 5> reference;
                // At least one non-reset negative-control frame must differ; otherwise this scene may hide MV errors.
                bool  negativeControlDiffers = false;
                float enabledMaxError = 0, negativeMaxError = 0;
                // 0: unjittered MV, cancellation off. 1: jittered MV, cancellation on. 2: jittered MV, cancellation off.
                for (uint32_t run = 0; run < 3; ++run)
                {
                    // Isolate temporal history between runs while keeping the same synthetic colour/depth inputs.
                    JitterGpuScene scene(device.context);
                    const uint32_t flags =
                        variant.flags | (fragment ? 0u : kFiComputeStages) | (run == 1 ? FFX_API_FG_CONTEXT_FLAG_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION : 0);
                    if (!scene.Initialize(flags, variant.render, variant.mvDepth, variant.display, sky))
                        UNIT_TEST_FAIL(scene.error + ", topology=" + std::to_string(variantIndex));
                    std::vector<uint8_t> source;
                    if (!unit_test::vk::ReadbackColorImage(device.context, scene.color, source, &error))
                        UNIT_TEST_FAIL(error);
                    // Reject non-finite or flat source images: a blank/constant image could make incorrect warps look equivalent.
                    float minimum = 1.0f, maximum = 0;
                    for (size_t byte = 0; byte < source.size(); byte += 4)
                    {
                        for (const float channel : DecodeRgb11(source.data() + byte))
                        {
                            UNIT_TEST_CHECK(std::isfinite(channel));
                            minimum = std::min(minimum, channel);
                            maximum = std::max(maximum, channel);
                        }
                    }
                    UNIT_TEST_CHECK(!source.empty() && maximum - minimum > 0.05f);
                    for (uint32_t frame = 0; frame < jitters.size(); ++frame)
                    {
                        // IDs 1 and 4 reset and copy the source; ID 5 checks recovery using the reset frame's jitter.
                        const bool           reset = frame == 0 || frame == 3;
                        std::array<float, 2> rawMotion{};
                        if (!reset)
                        {
                            // Ordinary geometry has true backward motion; sky is static and must use zero camera motion.
                            const std::array<float, 3> currentPoint{0, 0, -1};
                            const std::array<float, 3> previousPoint = sky ? currentPoint : std::array<float, 3>{0.0078125f, -0.00390625f, -1};
                            // current/previous are projected UV positions, not pixel coordinates or motion vectors.
                            // Only the reference removes jitter from MV generation; all runs pass actual jitter to prepare.
                            const auto current  = ProjectJitteredPoint(currentPoint, run == 0 ? FfxFloatCoords2D{0, 0} : jitters[frame], variant.render);
                            const auto previous = ProjectJitteredPoint(previousPoint, run == 0 ? FfxFloatCoords2D{0, 0} : jitters[frame - 1], variant.render);
                            const auto target = (flags & FFX_API_FG_CONTEXT_FLAG_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS) ? variant.display : variant.mvDepth;
                            // Encode current-to-previous UV displacement: SDK decoding multiplies by scale / target.
                            rawMotion = {(previous[0] - current[0]) * target.width / variant.scale.x,
                                         (previous[1] - current[1]) * target.height / variant.scale.y};
                        }
                        std::vector<uint8_t> pixels;
                        if (!scene.Dispatch(frame + 1, jitters[frame], variant.scale, rawMotion, reset, debug, pixels))
                            UNIT_TEST_FAIL(scene.error);
                        UNIT_TEST_CHECK(pixels.size() == source.size());
                        // Reset bypasses interpolation, so require an exact packed-texel copy even in debug mode.
                        if (reset && pixels != source)
                        {
                            const size_t byte = static_cast<size_t>(std::mismatch(pixels.begin(), pixels.end(), source.begin()).first - pixels.begin());
                            UNIT_TEST_FAIL("NFRU reset copy mismatch: topology=" + std::to_string(variantIndex) + ", run=" + std::to_string(run) +
                                           ", debug=" + std::to_string(debug) + ", frame=" + std::to_string(frame) + ", byte=" + std::to_string(byte) +
                                           ", actual=" + std::to_string(pixels[byte]) + ", expected=" + std::to_string(source[byte]));
                        }
                        if (run == 0)
                        {
                            reference[frame] = std::move(pixels);
                            continue;
                        }
                        // Worst absolute RGB-channel error across selected pixels, expressed in 1/255 units, not an average.
                        float maxError = 0;
                        for (uint32_t y = 0; y < variant.display.height; ++y)
                        {
                            for (uint32_t x = 0; x < variant.display.width; ++x)
                            {
                                // Debug cells 4/5 expose MV warps; cell 8 exposes the dynamic mask independently of neural OF fallback.
                                if (debug && !reset)
                                {
                                    const uint32_t cell = (y / (variant.display.height / 3)) * 3 + x / (variant.display.width / 3);
                                    if (cell != 4 && cell != 5 && cell != 8)
                                        continue;
                                }
                                const size_t offset   = (static_cast<size_t>(y) * variant.display.width + x) * 4;
                                const auto   actual   = DecodeRgb11(pixels.data() + offset);
                                const auto   expected = DecodeRgb11(reference[frame].data() + offset);
                                for (uint32_t channel = 0; channel < 3; ++channel)
                                {
                                    UNIT_TEST_CHECK(std::isfinite(actual[channel]) && std::isfinite(expected[channel]));
                                    // Preserve the 1/255 absolute RGB tolerance with the shader's actual packed-float output format.
                                    maxError = std::max(maxError, 255.0f * std::abs(actual[channel] - expected[channel]));
                                }
                            }
                        }
                        // Corrected MV must match the baseline. Sky must also match with cancellation disabled:
                        // the shader replaces game MV with camera motion, which must not receive jitter correction.
                        if ((run == 1 || sky) && maxError > 1)
                            UNIT_TEST_FAIL("NFRU jitter RGB mismatch: topology=" + std::to_string(variantIndex) + ", fragment=" + std::to_string(fragment) +
                                           ", debug=" + std::to_string(debug) + ", frame=" + std::to_string(frame) + ", maxError=" + std::to_string(maxError));
                        if (run == 2 && !reset)
                        {
                            negativeControlDiffers |= maxError > 1;
                            negativeMaxError = std::max(negativeMaxError, maxError);
                        }
                        if (run == 1)
                            enabledMaxError = std::max(enabledMaxError, maxError);
                    }
                }
                // Require a detectable error without cancellation, except where sky intentionally ignores game MV.
                if (!sky)
                    UNIT_TEST_CHECK(negativeControlDiffers);
                std::printf("NFRU jitter: topology=%zu fragment=%d debug=%d sky=%d max RGB error (1/255 units) enabled=%g disabled=%g\n",
                            variantIndex,
                            fragment,
                            debug,
                            sky,
                            enabledMaxError,
                            negativeMaxError);
                std::fflush(stdout);
            }
        }
        return true;
    }
}  // namespace

// Parameterless GPU regression; return the shared equivalence result for ordinary geometry on the compute path.
#if FRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES
UNIT_TEST_CASE(nfru_api, jitter_cancellation_gpu_compute)
{
    return RunJitterGpuEquivalence(false, false);
}
#endif

// Parameterless GPU regression; return the same equivalence result on the fragment path, including storage atomics.
UNIT_TEST_CASE(nfru_api, jitter_cancellation_gpu_fragment)
{
    return RunJitterGpuEquivalence(true, false);
}

// Parameterless GPU regression; return whether compute sky fallback remains unchanged with cancellation on or off.
#if FRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES
UNIT_TEST_CASE(nfru_api, jitter_cancellation_preserves_sky_motion_compute)
{
    return RunJitterGpuEquivalence(false, true);
}
#endif

// Parameterless GPU regression; return whether fragment sky fallback remains unchanged with cancellation on or off.
UNIT_TEST_CASE(nfru_api, jitter_cancellation_preserves_sky_motion_fragment)
{
    return RunJitterGpuEquivalence(true, true);
}

// Exercise floating-point Linear HDR and both packed PQ layouts using the same real-GPU regression.
static bool RunHdrGpuFormat(unit_test::vk::VulkanContext& vk, uint32_t apiFormat, VkFormat imageFormat, bool pq, bool downsample = false)
{
    VkFormatProperties formatProperties{};
    vkGetPhysicalDeviceFormatProperties(vk.physicalDevice, imageFormat, &formatProperties);
    constexpr VkFormatFeatureFlags kRequiredFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
    if ((formatProperties.optimalTilingFeatures & kRequiredFeatures) != kRequiredFeatures)
        UNIT_TEST_SKIP("Sampled color-attachment support is unavailable for HDR format " + std::to_string(apiFormat));

    std::string error;

    ffxContext           context = nullptr;
    unit_test::vk::Image presentColor{}, output{}, depth{}, motionVectors{};
    auto                 cleanup = [&]() {
        DestroyContextIfNeeded(context);
        unit_test::vk::DestroyImage(vk, motionVectors);
        unit_test::vk::DestroyImage(vk, depth);
        unit_test::vk::DestroyImage(vk, output);
        unit_test::vk::DestroyImage(vk, presentColor);
    };

    if (!vk.enabledFeatures.fragmentStoresAndAtomics)
    {
        cleanup();
        UNIT_TEST_SKIP("fragmentStoresAndAtomics is unavailable; the NFRU fragment HDR path was not executed");
    }
    std::string unavailableReason;
    if (!CheckNfruShaderCapabilities(vk, 0u, unavailableReason))
    {
        cleanup();
        UNIT_TEST_SKIP(unavailableReason);
    }

    const uint32_t           kWidth      = downsample ? 960 : 128;
    const uint32_t           kHeight     = downsample ? 540 : 64;
    const FfxApiDimensions2D mvDepthSize = downsample ? FfxApiDimensions2D{1440, 810} : FfxApiDimensions2D{kWidth, kHeight};
    // External color history exercises both PQ preprocess sources in the downsampled case.
    const uint32_t flags = FFX_API_FG_CONTEXT_FLAG_ENABLE_HIGH_DYNAMIC_RANGE | FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_DEPTH |
                           (downsample ? 0u : FFX_API_FG_CONTEXT_FLAG_MANAGE_PREVIOUS_COLOR);
    ffx::CreateContextDescFrameGenerationHdr hdr{};
    hdr.colorEncoding      = pq ? FFX_API_FG_COLOR_ENCODING_PQ_ST2084 : FFX_API_FG_COLOR_ENCODING_LINEAR;
    hdr.referenceWhiteNits = 203.0f;
    if (CreateNfruContext(vk, flags, kWidth, kHeight, kWidth, kHeight, context, mvDepthSize, apiFormat, ApiMessageSink, &hdr.header) != FFX_API_RETURN_OK)
    {
        cleanup();
        UNIT_TEST_FAIL("Failed to create HDR context for format " + std::to_string(apiFormat));
    }

    constexpr VkImageUsageFlags kInputUsage      = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    constexpr VkImageUsageFlags kColorInputUsage = kInputUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const VkImageUsageFlags     kOutputUsage     = unit_test::vk::GetOutputImageUsageFlags(false);
    if (!unit_test::vk::CreateImage2D(vk, kWidth, kHeight, imageFormat, kColorInputUsage, presentColor, &error) ||
        !unit_test::vk::CreateImage2D(vk, kWidth, kHeight, imageFormat, kOutputUsage, output, &error) ||
        !unit_test::vk::CreateImage2D(vk, mvDepthSize.width, mvDepthSize.height, VK_FORMAT_R32_SFLOAT, kInputUsage, depth, &error) ||
        !unit_test::vk::CreateImage2D(vk, mvDepthSize.width, mvDepthSize.height, VK_FORMAT_R16G16_SFLOAT, kInputUsage, motionVectors, &error) ||
        !unit_test::vk::ClearImage(vk, depth, {0.5f, 0.0f, 0.0f, 0.0f}, &error) ||
        !unit_test::vk::ClearImage(vk, motionVectors, {0.0f, 0.0f, 0.0f, 0.0f}, &error))
    {
        cleanup();
        UNIT_TEST_FAIL("Failed to create/initialize HDR test resources: " + error);
    }

    auto dispatchAndReadback =
        [&](uint64_t frameId, bool reset, float exposure, const std::array<float, 4>& color, std::vector<uint8_t>& outPixels, bool debugView = false) -> bool {
        auto encoded = color;
        if (pq)
        {
            for (size_t channel = 0; channel < 3; ++channel)
            {
                const double p   = std::pow(std::clamp(static_cast<double>(color[channel]) * 203.0 / 10000.0, 0.0, 1.0), 2610.0 / 16384.0);
                encoded[channel] = static_cast<float>(std::pow((3424.0 / 4096.0 + (2413.0 / 128.0) * p) / (1.0 + (2392.0 / 128.0) * p), 2523.0 / 32.0));
            }
        }
        if (!unit_test::vk::ClearImage(vk, presentColor, encoded, &error) || !unit_test::vk::ClearImage(vk, output, {0.0f, 0.0f, 0.0f, 0.0f}, &error))
            return false;
        const uint32_t dispatchFlags = FFX_API_FG_DISPATCH_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY | (debugView ? FFX_API_FG_DISPATCH_FLAG_DRAW_DEBUG_VIEW : 0u);
        if (ConfigureNfruContext(context, true, dispatchFlags, frameId) != FFX_API_RETURN_OK)
        {
            error = "ConfigureNfruContext failed";
            return false;
        }
        VkCommandBuffer commands = VK_NULL_HANDLE;
        if (!unit_test::vk::BeginCommandBuffer(vk, commands, &error))
            return false;

        ffx::DispatchDescFrameGenerationPrepareHdr hdrPrepare{};
        hdrPrepare.exposure = exposure;

        ffxApiDispatchDescFrameGenerationPrepare prepare{};
        prepare.header.type             = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE;
        prepare.header.pNext            = &hdrPrepare.header;
        prepare.frameID                 = frameId;
        prepare.commandList             = commands;
        prepare.jitterOffset            = {0.0f, 0.0f};
        prepare.motionVectorScale       = {static_cast<float>(mvDepthSize.width), static_cast<float>(mvDepthSize.height)};
        prepare.frameTimeDelta          = 16.6f;
        prepare.cameraNear              = 0.1f;
        prepare.cameraFar               = 1000.0f;
        prepare.cameraFovAngleVertical  = 1.2f;
        prepare.viewSpaceToMetersFactor = 1.0f;
        prepare.depth                   = unit_test::vk::PrepareApiInputImageResource(commands, depth);
        prepare.motionVectors           = unit_test::vk::PrepareApiInputImageResource(commands, motionVectors);
        if (downsample)
        {
            prepare.colorTm1 = unit_test::vk::PrepareApiInputImageResource(commands, presentColor);
        }
        unit_test::vk::SetIdentityMatrix(prepare.viewProjection);

        ffxApiDispatchDescFrameGeneration dispatch{};
        dispatch.header.type        = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
        dispatch.frameID            = frameId;
        dispatch.commandList        = commands;
        dispatch.reset              = reset;
        dispatch.presentColor       = unit_test::vk::PrepareApiInputImageResource(commands, presentColor);
        dispatch.outputs[0]         = unit_test::vk::PrepareApiOutputImageResource(commands, output, false);
        dispatch.numGeneratedFrames = 1;

        const auto prepRc = ffxDispatch(&context, &prepare.header);
        const auto dispRc = prepRc == FFX_API_RETURN_OK ? ffxDispatch(&context, &dispatch.header) : prepRc;
        if (dispRc != FFX_API_RETURN_OK)
        {
            vkFreeCommandBuffers(vk.device, vk.commandPool, 1, &commands);
            error = "ffxDispatch failed with code " + std::to_string(dispRc);
            return false;
        }
        return unit_test::vk::SubmitCommandBuffer(vk, commands, &error) && unit_test::vk::ReadbackColorImage(vk, output, outPixels, &error);
    };

    const auto decode = [pq, imageFormat](const uint8_t* data, bool linearizePq = true) -> std::array<float, 3> {
        if (!pq)
            return DecodeRgb16(data);
        uint32_t packed = 0;
        std::memcpy(&packed, data, sizeof(packed));
        const uint32_t       redShift = imageFormat == VK_FORMAT_A2R10G10B10_UNORM_PACK32 ? 20 : 0;
        std::array<float, 3> rgb{};
        const uint32_t       shifts[] = {redShift, 10, 20 - redShift};
        for (size_t channel = 0; channel < 3; ++channel)
        {
            const double code = ((packed >> shifts[channel]) & 1023u) / 1023.0;
            if (!linearizePq)
            {
                rgb[channel] = static_cast<float>(code);
                continue;
            }
            const double p = std::pow(code, 32.0 / 2523.0);
            rgb[channel] =
                static_cast<float>(10000.0 / 203.0 * std::pow(std::max(p - 3424.0 / 4096.0, 0.0) / (2413.0 / 128.0 - (2392.0 / 128.0) * p), 16384.0 / 2610.0));
        }
        return rgb;
    };
    std::vector<uint8_t> pixels;
    // Frame 1 (reset): verify unexposed linear >1.0 channel isolation on reset copy.
    if (!dispatchAndReadback(1, true, 0.25f, {12.0f, 4.0f, 1.5f, 1.0f}, pixels))
    {
        cleanup();
        UNIT_TEST_FAIL("Frame 1 reset dispatch failed: " + error);
    }
    const size_t texelSize    = pq ? 4u : 8u;
    const size_t centerOffset = ((static_cast<size_t>(kHeight) / 2) * kWidth + (kWidth / 2)) * texelSize;
    const auto   resetCenter  = decode(pixels.data() + centerOffset);
    if (!std::isfinite(resetCenter[0]) || !std::isfinite(resetCenter[1]) || !std::isfinite(resetCenter[2]) || std::abs(resetCenter[0] - 12.0f) > 0.25f ||
        std::abs(resetCenter[1] - 4.0f) > 0.125f || std::abs(resetCenter[2] - 1.5f) > 0.125f)
    {
        cleanup();
        UNIT_TEST_FAIL("Unexpected HDR reset copy RGB values");
    }

    // Frame 2 (interpolated): verify highlights >1.0 survive full NFRU HDR pipeline without LDR clipping or channel swap.
    if (!dispatchAndReadback(2, false, 2.0f, {12.0f, 4.0f, 1.5f, 1.0f}, pixels))
    {
        cleanup();
        UNIT_TEST_FAIL("Frame 2 interpolated dispatch failed: " + error);
    }
    for (size_t i = 0; i < pixels.size(); i += texelSize)
    {
        const auto rgb = decode(pixels.data() + i);
        if (!std::isfinite(rgb[0]) || !std::isfinite(rgb[1]) || !std::isfinite(rgb[2]))
        {
            cleanup();
            UNIT_TEST_FAIL("Non-finite output detected in HDR highlight interpolation");
        }
    }
    const auto interpCenter = decode(pixels.data() + centerOffset);
    if (!(interpCenter[0] > 6.0f && interpCenter[1] > 2.0f && interpCenter[2] > 1.0f && interpCenter[0] > interpCenter[1] && interpCenter[1] > interpCenter[2]))
    {
        cleanup();
        UNIT_TEST_FAIL("HDR interpolated highlights lost range or channel ordering");
    }

    // Frame 3 (extreme values + high exposure): verify FP16 clamps cleanly without NaN/+Inf overflow.
    if (!dispatchAndReadback(3, false, 8.0f, {64000.0f, 64000.0f, 64000.0f, 1.0f}, pixels))
    {
        cleanup();
        UNIT_TEST_FAIL("Frame 3 extreme-value dispatch failed: " + error);
    }
    for (size_t i = 0; i < pixels.size(); i += texelSize)
    {
        const auto rgb = decode(pixels.data() + i);
        if (!std::isfinite(rgb[0]) || !std::isfinite(rgb[1]) || !std::isfinite(rgb[2]) || rgb[0] > 65504.0f || rgb[1] > 65504.0f || rgb[2] > 65504.0f)
        {
            cleanup();
            UNIT_TEST_FAIL("Extreme HDR output overflowed the finite limit");
        }
    }

#if FRAMEINTERPOLATION_ENABLE_DEBUG_VIEW
    if (downsample)
    {
        if (!dispatchAndReadback(4, false, 2.0f, {12.0f, 4.0f, 1.5f, 1.0f}, pixels) ||
            !dispatchAndReadback(5, false, 2.0f, {12.0f, 4.0f, 1.5f, 1.0f}, pixels, true))
        {
            cleanup();
            UNIT_TEST_FAIL("Downsampled PQ debug dispatch failed: " + error);
        }
        // After reseeding history, optical-flow cells 6/7 expose M1/P1 network inputs without MV-hole hash fill.
        const std::array<float, 3> expected = {0.96f, 0.32f, 0.12f};
        for (const uint32_t x : {kWidth / 6, kWidth / 2})
        {
            const auto mapped = decode(pixels.data() + ((5 * static_cast<size_t>(kHeight) / 6) * kWidth + x) * 4, false);
            for (size_t channel = 0; channel < expected.size(); ++channel)
            {
                if (!std::isfinite(mapped[channel]) || std::abs(mapped[channel] - expected[channel]) > 0.02f)
                {
                    cleanup();
                    UNIT_TEST_FAIL("Downsampled PQ network input mismatch: x=" + std::to_string(x) + ", channel=" + std::to_string(channel) +
                                   ", actual=" + std::to_string(mapped[channel]) + ", expected=" + std::to_string(expected[channel]));
                }
            }
        }
    }
#endif

    cleanup();
    return true;
}

UNIT_TEST_CASE(nfru_api, hdr_gpu_fragment_preserves_highlights_and_channel_order)
{
    unit_test::vk::VulkanContext vk{};
    std::string                  error;
    if (!unit_test::vk::InitializeVulkanContext(vk, &error))
        UNIT_TEST_FAIL(error);
    const bool result = RunHdrGpuFormat(vk, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, false) &&
                        RunHdrGpuFormat(vk, FFX_API_SURFACE_FORMAT_B10G10R10A2_UNORM, VK_FORMAT_A2R10G10B10_UNORM_PACK32, true) &&
                        RunHdrGpuFormat(vk, FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM, VK_FORMAT_A2B10G10R10_UNORM_PACK32, true) &&
                        RunHdrGpuFormat(vk, FFX_API_SURFACE_FORMAT_B10G10R10A2_UNORM, VK_FORMAT_A2R10G10B10_UNORM_PACK32, true, true) &&
                        RunHdrGpuFormat(vk, FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM, VK_FORMAT_A2B10G10R10_UNORM_PACK32, true, true);
    unit_test::vk::DestroyVulkanContext(vk);
    return result;
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization): unit_test AutoRegister macro
UNIT_TEST_CASE(nfru_api, query_prerequisites_validates_inputs_and_matches_device)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL("Vulkan init failed: " + errorMessage);
    }

    FfxApiPrerequisiteResult                   result{};
    ffx::QueryDescFrameGenerationPrerequisites query{};
    ffx::QueryBackendVKPrerequisitesDesc       vkDesc{};
    vkDesc.vkInstance            = vkContext.instance;
    vkDesc.vkPhysicalDevice      = vkContext.physicalDevice;
    vkDesc.vkGetInstanceProcAddr = vkContext.getInstanceProcAddr;

    UNIT_TEST_CHECK(ffx::Query(query, vkDesc) == ffx::ReturnCode::ErrorParameter);
    query.pOutResult = &result;

    int          dummyObj   = 0;
    ffx::Context nonNullCtx = &dummyObj;
    UNIT_TEST_CHECK(ffx::Query(nonNullCtx, query, vkDesc) == ffx::ReturnCode::ErrorParameter);

    const ffx::ReturnCode queryRc = ffx::Query(query, vkDesc);
    const bool            hasNfru = vkContext.enabledFeatures.tensors && vkContext.enabledFeatures.dataGraph && vkContext.enabledFeatures.dataGraphOpticalFlow;
    unit_test::vk::DestroyVulkanContext(vkContext);

    UNIT_TEST_CHECK(queryRc == ffx::ReturnCode::Ok);
    if (hasNfru)
    {
        UNIT_TEST_CHECK(result.support != FFX_API_PREREQUISITE_SUPPORT_UNSUPPORTED);
        UNIT_TEST_CHECK((result.support == FFX_API_PREREQUISITE_SUPPORT_SUPPORTED) == (result.reasons == 0u));
    }
    else
    {
        UNIT_TEST_CHECK(result.support == FFX_API_PREREQUISITE_SUPPORT_UNSUPPORTED);
        UNIT_TEST_CHECK(result.reasons != 0u);
    }
    return true;
}
