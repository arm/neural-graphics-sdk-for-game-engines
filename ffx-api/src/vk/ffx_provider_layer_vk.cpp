/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "ffx_provider_layer_vk.h"
#include "NGFiRuntime.h"
#include "NGLayerDirectOutput.h"
#include "NGLayerSharedState.h"
#include <ffx_api/vk/ffx_api_layer.hpp>

#include <cstddef>
#include <mutex>
#include <type_traits>
#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

static constexpr const char* ffxLogComponentName()
{
    return "Layer API";
}

ffxProvider_Layer_VK ffxProvider_Layer_VK::Instance;

namespace
{
    using SetQueueRoleIndices = void (*)(uint32_t, uint32_t, uint32_t, uint32_t);
    using SetPacingEnabled    = FfxErrorCode (*)(uint32_t);

    constexpr std::size_t AlignUp(std::size_t value, std::size_t alignment)
    {
        return ((value + alignment - 1) / alignment) * alignment;
    }

    static_assert(FFX_API_EFFECT_ID_LAYER_VK == 0x00100000u);
    static_assert(FFX_API_QUERY_DESC_TYPE_LAYER_CONTEXT_VK == 0x00100001u);
    static_assert(FFX_API_CONFIGURE_DESC_TYPE_LAYER_INPUT_VK == 0x00100002u);
    static_assert(FFX_API_QUERY_DESC_TYPE_LAYER_STATUS_VK == 0x00100003u);
    static_assert(FFX_API_QUERY_DESC_TYPE_LAYER_DIRECT_OUTPUT_VK == 0x00100004u);
    static_assert(FFX_API_CONFIGURE_DESC_TYPE_LAYER_QUEUE_ROLES_VK == 0x00100005u);
    static_assert(FFX_API_CONFIGURE_DESC_TYPE_LAYER_FRAME_GENERATION_VK == 0x00100006u);
    static_assert(FFX_API_CONFIGURE_DESC_TYPE_LAYER_PACING_MODE_VK == 0x00100007u);
    static_assert(FFX_API_CONFIGURE_DESC_TYPE_LAYER_TARGET_HZ_VK == 0x00100008u);
    static_assert(FFX_API_CONFIGURE_DESC_TYPE_LAYER_PACING_ENABLE_VK == 0x00100009u);

    static_assert(FFX_API_LAYER_PACING_MODE_SOURCE_TARGET == 0);
    static_assert(FFX_API_LAYER_PACING_MODE_FEEDBACK == 1);
    static_assert(FFX_API_LAYER_PACING_MODE_RELATIVE_DEADLINE == 2);
    static_assert(FFX_API_LAYER_INPUT_GENERATED_VK == NGFiInputGenerated);
    static_assert(FFX_API_LAYER_INPUT_UI_VK == NGFiInputUi);
    static_assert(FFX_API_LAYER_INPUT_REAL_FRAME_UI_VK == NGFiInputRealFrameUi);
    static_assert(FFX_API_LAYER_INPUT_UI_PREMUL_VK == NGFiInputUiPremul);
    static_assert(FFX_API_LAYER_INPUT_GENERATED_TRANSFER_SRC_VK == NGFiInputGeneratedTransferSrc);
    static_assert(FFX_API_LAYER_RECREATION_STATE_UNAVAILABLE == NGFiRecreationStateUnavailable);
    static_assert(FFX_API_LAYER_RECREATION_STATE_INACTIVE == NGFiRecreationStateInactive);
    static_assert(FFX_API_LAYER_RECREATION_STATE_ACTIVE == NGFiRecreationStateActive);
    static_assert(FFX_API_LAYER_OUTPUT_UNAVAILABLE_VK == 0);
    static_assert(FFX_API_LAYER_OUTPUT_READY_VK == 1);
    static_assert(FFX_API_LAYER_OUTPUT_BUSY_VK == 2);

    static_assert(std::is_standard_layout_v<ffxQueryDescLayerContextVK> && std::is_trivially_copyable_v<ffxQueryDescLayerContextVK>);
    static_assert(offsetof(ffxQueryDescLayerContextVK, header) == 0);
    static_assert(offsetof(ffxQueryDescLayerContextVK, layerModule) == sizeof(ffxQueryDescHeader));
    static_assert(offsetof(ffxQueryDescLayerContextVK, pOutContext) == sizeof(ffxQueryDescHeader) + sizeof(void*));
    static_assert(alignof(ffxQueryDescLayerContextVK) == alignof(ffxQueryDescHeader));
    static_assert(sizeof(ffxQueryDescLayerContextVK) == AlignUp(sizeof(ffxQueryDescHeader) + sizeof(void*) + sizeof(ffxContext*), alignof(ffxQueryDescHeader)));

    constexpr std::size_t pacingDescAlignment = alignof(ffxConfigureDescHeader);
    constexpr std::size_t pacingDescSize      = AlignUp(sizeof(ffxConfigureDescHeader) + sizeof(uint32_t), pacingDescAlignment);
    static_assert(std::is_standard_layout_v<ffxConfigureDescLayerPacingModeVK> && std::is_trivially_copyable_v<ffxConfigureDescLayerPacingModeVK>);
    static_assert(offsetof(ffxConfigureDescLayerPacingModeVK, header) == 0);
    static_assert(offsetof(ffxConfigureDescLayerPacingModeVK, framePacingMode) == sizeof(ffxConfigureDescHeader));
    static_assert(sizeof(ffxConfigureDescLayerPacingModeVK) == pacingDescSize);
    static_assert(alignof(ffxConfigureDescLayerPacingModeVK) == pacingDescAlignment);
    static_assert(std::is_standard_layout_v<ffxConfigureDescLayerTargetHzVK> && std::is_trivially_copyable_v<ffxConfigureDescLayerTargetHzVK>);
    static_assert(offsetof(ffxConfigureDescLayerTargetHzVK, header) == 0);
    static_assert(offsetof(ffxConfigureDescLayerTargetHzVK, targetOutputHz) == sizeof(ffxConfigureDescHeader));
    static_assert(sizeof(ffxConfigureDescLayerTargetHzVK) == pacingDescSize);
    static_assert(alignof(ffxConfigureDescLayerTargetHzVK) == pacingDescAlignment);
    static_assert(std::is_standard_layout_v<ffxConfigureDescLayerPacingEnableVK> && std::is_trivially_copyable_v<ffxConfigureDescLayerPacingEnableVK>);
    static_assert(offsetof(ffxConfigureDescLayerPacingEnableVK, header) == 0);
    static_assert(offsetof(ffxConfigureDescLayerPacingEnableVK, pacingEnabled) == sizeof(ffxConfigureDescHeader));
    static_assert(sizeof(ffxConfigureDescLayerPacingEnableVK) == pacingDescSize);
    static_assert(alignof(ffxConfigureDescLayerPacingEnableVK) == pacingDescAlignment);
    static_assert(std::is_standard_layout_v<ffxConfigureDescLayerFrameGenerationVK> && std::is_trivially_copyable_v<ffxConfigureDescLayerFrameGenerationVK>);
    static_assert(offsetof(ffxConfigureDescLayerFrameGenerationVK, header) == 0);
    static_assert(offsetof(ffxConfigureDescLayerFrameGenerationVK, frameGenerationEnabled) == sizeof(ffxConfigureDescHeader));
    static_assert(sizeof(ffxConfigureDescLayerFrameGenerationVK) == pacingDescSize);
    static_assert(alignof(ffxConfigureDescLayerFrameGenerationVK) == pacingDescAlignment);

    static_assert(std::is_standard_layout_v<ffxConfigureDescLayerQueueRolesVK> && std::is_trivially_copyable_v<ffxConfigureDescLayerQueueRolesVK>);
    static_assert(offsetof(ffxConfigureDescLayerQueueRolesVK, header) == 0);
    static_assert(offsetof(ffxConfigureDescLayerQueueRolesVK, gameQueueFamily) == sizeof(ffxConfigureDescHeader));
    static_assert(offsetof(ffxConfigureDescLayerQueueRolesVK, gameQueueIndex) == sizeof(ffxConfigureDescHeader) + sizeof(uint32_t));
    static_assert(offsetof(ffxConfigureDescLayerQueueRolesVK, presentQueueFamily) == sizeof(ffxConfigureDescHeader) + 2 * sizeof(uint32_t));
    static_assert(offsetof(ffxConfigureDescLayerQueueRolesVK, presentQueueIndex) == sizeof(ffxConfigureDescHeader) + 3 * sizeof(uint32_t));
    static_assert(alignof(ffxConfigureDescLayerQueueRolesVK) == pacingDescAlignment);
    static_assert(sizeof(ffxConfigureDescLayerQueueRolesVK) == AlignUp(sizeof(ffxConfigureDescHeader) + 4 * sizeof(uint32_t), pacingDescAlignment));

    static_assert(sizeof(VkImage) == sizeof(uint64_t));
    static_assert(sizeof(VkFormat) == sizeof(uint32_t));
    constexpr std::size_t inputDescAlignment   = alignof(ffxConfigureDescHeader) > alignof(VkImage) ? alignof(ffxConfigureDescHeader) : alignof(VkImage);
    constexpr std::size_t generatedImageOffset = AlignUp(sizeof(ffxConfigureDescHeader) + 2 * sizeof(uint32_t), alignof(VkImage));
    static_assert(std::is_standard_layout_v<ffxConfigureDescLayerInputVK> && std::is_trivially_copyable_v<ffxConfigureDescLayerInputVK>);
    static_assert(offsetof(ffxConfigureDescLayerInputVK, header) == 0);
    static_assert(offsetof(ffxConfigureDescLayerInputVK, flags) == sizeof(ffxConfigureDescHeader));
    static_assert(offsetof(ffxConfigureDescLayerInputVK, realFrameHasUi) == sizeof(ffxConfigureDescHeader) + sizeof(uint32_t));
    static_assert(offsetof(ffxConfigureDescLayerInputVK, generatedImage) == generatedImageOffset);
    static_assert(offsetof(ffxConfigureDescLayerInputVK, uiImage) == generatedImageOffset + sizeof(VkImage));
    static_assert(offsetof(ffxConfigureDescLayerInputVK, uiFormat) == generatedImageOffset + 2 * sizeof(VkImage));
    static_assert(offsetof(ffxConfigureDescLayerInputVK, width) == generatedImageOffset + 2 * sizeof(VkImage) + sizeof(VkFormat));
    static_assert(offsetof(ffxConfigureDescLayerInputVK, height) == generatedImageOffset + 2 * sizeof(VkImage) + sizeof(VkFormat) + sizeof(uint32_t));
    static_assert(alignof(ffxConfigureDescLayerInputVK) == inputDescAlignment);
    static_assert(sizeof(ffxConfigureDescLayerInputVK) ==
                  AlignUp(generatedImageOffset + 2 * sizeof(VkImage) + sizeof(VkFormat) + 2 * sizeof(uint32_t), inputDescAlignment));

    static_assert(std::is_standard_layout_v<FfxApiLayerStatusVK> && std::is_trivially_copyable_v<FfxApiLayerStatusVK>);
    static_assert(offsetof(FfxApiLayerStatusVK, swapchainId) == 0);
    static_assert(offsetof(FfxApiLayerStatusVK, physicalPresentCount) == sizeof(uint64_t));
    static_assert(offsetof(FfxApiLayerStatusVK, lastPhysicalPresentNs) == 2 * sizeof(uint64_t));
    static_assert(offsetof(FfxApiLayerStatusVK, recreationState) == 3 * sizeof(uint64_t));
    static_assert(offsetof(FfxApiLayerStatusVK, frameGenerationEnabled) == 3 * sizeof(uint64_t) + sizeof(int32_t));
    static_assert(offsetof(FfxApiLayerStatusVK, hasExtendedState) == 3 * sizeof(uint64_t) + sizeof(int32_t) + sizeof(uint32_t));
    static_assert(alignof(FfxApiLayerStatusVK) == alignof(uint64_t));
    static_assert(sizeof(FfxApiLayerStatusVK) == AlignUp(3 * sizeof(uint64_t) + sizeof(int32_t) + 2 * sizeof(uint32_t), alignof(uint64_t)));

    static_assert(std::is_standard_layout_v<ffxQueryDescLayerStatusVK> && std::is_trivially_copyable_v<ffxQueryDescLayerStatusVK>);
    static_assert(offsetof(ffxQueryDescLayerStatusVK, header) == 0);
    static_assert(offsetof(ffxQueryDescLayerStatusVK, pOutStatus) == sizeof(ffxQueryDescHeader));
    static_assert(alignof(ffxQueryDescLayerStatusVK) == alignof(ffxQueryDescHeader));
    static_assert(sizeof(ffxQueryDescLayerStatusVK) == AlignUp(sizeof(ffxQueryDescHeader) + sizeof(FfxApiLayerStatusVK*), alignof(ffxQueryDescHeader)));

    constexpr std::size_t directOutputAlignment = alignof(ffxQueryDescHeader) > alignof(FfxApiResource) ? alignof(ffxQueryDescHeader) : alignof(FfxApiResource);
    constexpr std::size_t directOutputResourceOffset = AlignUp(sizeof(ffxQueryDescHeader) + 3 * sizeof(uint32_t), alignof(FfxApiResource));
    static_assert(std::is_standard_layout_v<ffxQueryDescLayerDirectOutputVK> && std::is_trivially_copyable_v<ffxQueryDescLayerDirectOutputVK>);
    static_assert(offsetof(ffxQueryDescLayerDirectOutputVK, header) == 0);
    static_assert(offsetof(ffxQueryDescLayerDirectOutputVK, width) == sizeof(ffxQueryDescHeader));
    static_assert(offsetof(ffxQueryDescLayerDirectOutputVK, height) == sizeof(ffxQueryDescHeader) + sizeof(uint32_t));
    static_assert(offsetof(ffxQueryDescLayerDirectOutputVK, status) == sizeof(ffxQueryDescHeader) + 2 * sizeof(uint32_t));
    static_assert(offsetof(ffxQueryDescLayerDirectOutputVK, output) == directOutputResourceOffset);
    static_assert(alignof(ffxQueryDescLayerDirectOutputVK) == directOutputAlignment);
    static_assert(sizeof(ffxQueryDescLayerDirectOutputVK) == AlignUp(directOutputResourceOffset + sizeof(FfxApiResource), directOutputAlignment));

    struct LayerContext
    {
        InternalContextHeader                     header{&ffxProvider_Layer_VK::Instance};
        void*                                     module              = nullptr;
        NGLayerSharedState*                       state               = nullptr;
        PFN_NGLayerGetDirectInterpolationOutputV2 directOutput        = nullptr;
        SetQueueRoleIndices                       setQueueRoleIndices = nullptr;
        SetPacingEnabled                          setPacingEnabled    = nullptr;

        bool hasExtendedState = false;
    };

    const NGFiRuntimeApi* TryRuntime()
    {
        static const NGFiRuntimeApi* const api = ffxGetFiRuntimeApiVK(NGFiRuntimeVersion, sizeof(NGFiRuntimeApi));
        return api;
    }

    LayerContext context;
    std::mutex   contextMutex;

    template <typename Function>
    Function GetLayerFunction(void* module, const char* name)
    {
#if defined(_WIN32)
        return reinterpret_cast<Function>(GetProcAddress(static_cast<HMODULE>(module), name));
#else
        return reinterpret_cast<Function>(dlsym(module, name));
#endif
    }

}  // namespace

bool ffxProvider_Layer_VK::CanProvide(uint64_t type) const
{
    return (type & FFX_API_EFFECT_MASK) == FFX_API_EFFECT_ID_LAYER_VK;
}

uint64_t ffxProvider_Layer_VK::GetId() const
{
    return 0x4e474c5901000000ull;
}

const char* ffxProvider_Layer_VK::GetVersionName() const
{
    return "Layer access 1.0";
}

ffxReturnCode_t ffxProvider_Layer_VK::CreateContext(ffxContext*, ffxCreateContextDescHeader*, Allocator&) const
{
    ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, "Acquire the borrowed Layer context with ffxQuery, not ffxCreateContext.");
    return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
}

ffxReturnCode_t ffxProvider_Layer_VK::DestroyContext(ffxContext*, Allocator&) const
{
    ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, "The borrowed Layer context must not be destroyed.");
    return FFX_API_RETURN_ERROR_PARAMETER;
}

ffxReturnCode_t ffxProvider_Layer_VK::Configure(ffxContext* input, const ffxConfigureDescHeader* desc) const
{
    std::lock_guard<std::mutex> lock(contextMutex);
    VERIFY(input && *input == &context && context.state, FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(desc && !desc->pNext, FFX_API_RETURN_ERROR_PARAMETER);
    if (auto request = ffx::DynamicCast<ffxConfigureDescLayerPacingEnableVK>(desc))
    {
        VERIFY(request->pacingEnabled <= 1, FFX_API_RETURN_ERROR_PARAMETER);
        VERIFY(context.setPacingEnabled, FFX_API_RETURN_NO_PROVIDER);
        const FfxErrorCode result = context.setPacingEnabled(request->pacingEnabled);
        VERIFY(result != FFX_ERROR_INVALID_ARGUMENT, FFX_API_RETURN_ERROR_PARAMETER);
        TRY2(result);
        return FFX_API_RETURN_OK;
    }
    if (auto request = ffx::DynamicCast<ffxConfigureDescLayerQueueRolesVK>(desc))
    {
        VERIFY(context.setQueueRoleIndices, FFX_API_RETURN_NO_PROVIDER);
        context.setQueueRoleIndices(request->gameQueueFamily, request->gameQueueIndex, request->presentQueueFamily, request->presentQueueIndex);
        return FFX_API_RETURN_OK;
    }
    const NGFiRuntimeApi* runtime = TryRuntime();
    VERIFY(runtime, FFX_API_RETURN_NO_PROVIDER);
    if (auto request = ffx::DynamicCast<ffxConfigureDescLayerFrameGenerationVK>(desc))
    {
        VERIFY(request->frameGenerationEnabled <= 1, FFX_API_RETURN_ERROR_PARAMETER);
        TRY2(runtime->configureFrameGeneration(request->frameGenerationEnabled));
        return FFX_API_RETURN_OK;
    }
    if (auto request = ffx::DynamicCast<ffxConfigureDescLayerPacingModeVK>(desc))
    {
        VERIFY(runtime->setPacingMode, FFX_API_RETURN_NO_PROVIDER);
        const FfxErrorCode result = runtime->setPacingMode(request->framePacingMode);
        VERIFY(result != FFX_ERROR_INVALID_ARGUMENT, FFX_API_RETURN_ERROR_PARAMETER);
        TRY2(result);
        return FFX_API_RETURN_OK;
    }
    if (auto request = ffx::DynamicCast<ffxConfigureDescLayerTargetHzVK>(desc))
    {
        VERIFY(runtime->setTargetHz, FFX_API_RETURN_NO_PROVIDER);
        const FfxErrorCode result = runtime->setTargetHz(request->targetOutputHz);
        VERIFY(result != FFX_ERROR_INVALID_ARGUMENT, FFX_API_RETURN_ERROR_PARAMETER);
        TRY2(result);
        return FFX_API_RETURN_OK;
    }
    VERIFY(desc->type == FFX_API_CONFIGURE_DESC_TYPE_LAYER_INPUT_VK, FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE);
    const auto&        request    = *reinterpret_cast<const ffxConfigureDescLayerInputVK*>(desc);
    constexpr uint32_t validFlags = FFX_API_LAYER_INPUT_GENERATED_VK | FFX_API_LAYER_INPUT_UI_VK | FFX_API_LAYER_INPUT_REAL_FRAME_UI_VK |
                                    FFX_API_LAYER_INPUT_UI_PREMUL_VK | FFX_API_LAYER_INPUT_GENERATED_TRANSFER_SRC_VK;
    VERIFY(request.flags && !(request.flags & ~validFlags), FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(!(request.flags & FFX_API_LAYER_INPUT_REAL_FRAME_UI_VK) || request.realFrameHasUi <= 1, FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(!(request.flags & FFX_API_LAYER_INPUT_REAL_FRAME_UI_VK) || context.hasExtendedState, FFX_API_RETURN_NO_PROVIDER);
    const bool publishUi = (request.flags & FFX_API_LAYER_INPUT_UI_VK) && request.uiImage != VK_NULL_HANDLE;
    VERIFY(!publishUi || NGFiIsSupportedUiFormat(request.uiFormat), FFX_API_RETURN_ERROR_PARAMETER);

    const NGFiLayerInput layerInput{
        request.flags,
        request.realFrameHasUi,
        request.generatedImage,
        request.uiImage,
        request.uiFormat,
        request.width,
        request.height,
    };
    const FfxErrorCode result = runtime->publishInput(&layerInput);
    VERIFY(result != FFX_ERROR_INVALID_ARGUMENT, FFX_API_RETURN_ERROR_PARAMETER);
    TRY2(result);
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxProvider_Layer_VK::Query(ffxContext* input, ffxQueryDescHeader* desc) const
{
    VERIFY(desc, FFX_API_RETURN_ERROR_PARAMETER);
    if (desc->type == FFX_API_QUERY_DESC_TYPE_LAYER_CONTEXT_VK)
    {
        auto* request = reinterpret_cast<ffxQueryDescLayerContextVK*>(desc);
        VERIFY(request->pOutContext, FFX_API_RETURN_ERROR_PARAMETER);
        *request->pOutContext = nullptr;
        VERIFY(!input && !desc->pNext && request->layerModule, FFX_API_RETURN_ERROR_PARAMETER);
        std::lock_guard<std::mutex> lock(contextMutex);
        if (!context.state)
        {
            auto                getState         = GetLayerFunction<PFN_NGLayerGetSharedStateV1>(request->layerModule, "NGLayerGetSharedStateV1");
            NGLayerSharedState* state            = nullptr;
            bool                hasExtendedState = false;
            if (getState)
            {
                state            = getState(NGLayerSharedStateLayout, sizeof(NGLayerSharedState));
                hasExtendedState = state != nullptr;
            }
            VERIFY(state, FFX_API_RETURN_NO_PROVIDER);
            const NGFiRuntimeApi* runtime = TryRuntime();
            VERIFY(runtime, FFX_API_RETURN_NO_PROVIDER);
            auto* runtimeState = static_cast<NGLayerSharedState*>(runtime->getState(NGLayerSharedStateLayout, sizeof(NGLayerSharedState)));
            VERIFY(state == runtimeState, FFX_API_RETURN_NO_PROVIDER);
            state = runtimeState;
            ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_INFO, "Bound Layer provider context to FI runtime.");
            context.module              = request->layerModule;
            context.state               = state;
            context.hasExtendedState    = hasExtendedState;
            context.directOutput        = runtime->directOutput;
            context.setQueueRoleIndices = GetLayerFunction<SetQueueRoleIndices>(request->layerModule, "NGLayer_SetQueueRoleIndices");
            context.setPacingEnabled    = GetLayerFunction<SetPacingEnabled>(request->layerModule, "NGLayer_SetPacingEnabled");
        }
        VERIFY(context.module == request->layerModule, FFX_API_RETURN_ERROR_PARAMETER);
        *request->pOutContext = &context;
        return FFX_API_RETURN_OK;
    }
    std::lock_guard<std::mutex> lock(contextMutex);
    VERIFY(input && *input == &context && context.state, FFX_API_RETURN_ERROR_PARAMETER);
    VERIFY(!desc->pNext, FFX_API_RETURN_ERROR_PARAMETER);
    switch (desc->type)
    {
    case FFX_API_QUERY_DESC_TYPE_LAYER_STATUS_VK:
    {
        auto& request = *reinterpret_cast<ffxQueryDescLayerStatusVK*>(desc);
        VERIFY(request.pOutStatus, FFX_API_RETURN_ERROR_PARAMETER);
        const NGFiRuntimeApi* runtime = TryRuntime();
        VERIFY(runtime, FFX_API_RETURN_NO_PROVIDER);
        NGFiLayerStatus runtimeStatus{};
        runtime->getStatus(&runtimeStatus);
        FfxApiLayerStatusVK status{};
        status.swapchainId            = runtimeStatus.swapchainId;
        status.physicalPresentCount   = runtimeStatus.physicalPresentCount;
        status.lastPhysicalPresentNs  = runtimeStatus.lastPhysicalPresentNs;
        status.recreationState        = runtimeStatus.recreationState;
        status.frameGenerationEnabled = runtimeStatus.frameGenerationEnabled;
        status.hasExtendedState       = context.hasExtendedState ? 1u : 0u;
        *request.pOutStatus           = status;
        return FFX_API_RETURN_OK;
    }
    case FFX_API_QUERY_DESC_TYPE_LAYER_DIRECT_OUTPUT_VK:
    {
        auto& request  = *reinterpret_cast<ffxQueryDescLayerDirectOutputVK*>(desc);
        request.output = {};
        request.status = FFX_API_LAYER_OUTPUT_UNAVAILABLE_VK;
        if (!context.directOutput)
            return FFX_API_RETURN_OK;
        FfxResource        output{};
        const FfxErrorCode result = context.directOutput(request.width, request.height, &output);
        if (result == FFX_ERROR_RESOURCE_BUSY)
        {
            request.status = FFX_API_LAYER_OUTPUT_BUSY_VK;
            return FFX_API_RETURN_OK;
        }
        if (result == FFX_ERROR_INVALID_ARGUMENT)
            return FFX_API_RETURN_OK;
        TRY2(result);
        VERIFY(output.resource, FFX_API_RETURN_ERROR_RUNTIME_ERROR);
        request.output.resource             = output.resource;
        request.output.state                = static_cast<uint32_t>(output.state);
        request.output.description.type     = static_cast<uint32_t>(output.description.type);
        request.output.description.format   = static_cast<uint32_t>(output.description.format);
        request.output.description.width    = output.description.width;
        request.output.description.height   = output.description.height;
        request.output.description.depth    = output.description.depth;
        request.output.description.mipCount = output.description.mipCount;
        request.output.description.flags    = static_cast<uint32_t>(output.description.flags);
        request.output.description.usage    = static_cast<uint32_t>(output.description.usage);
        request.status                      = FFX_API_LAYER_OUTPUT_READY_VK;
        return FFX_API_RETURN_OK;
    }
    default:
        ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, "Unsupported Layer Query descriptor.");
        return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }
}

ffxReturnCode_t ffxProvider_Layer_VK::Dispatch(ffxContext*, const ffxDispatchDescHeader*) const
{
    ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, "Layer access does not support Dispatch descriptors.");
    return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
}

extern "C" NGFI_API const NGFiRuntimeApi* NGFiGetRuntimeApi(uint64_t version, uint64_t size)
{
    return ffxGetFiRuntimeApiVK(version, size);
}
