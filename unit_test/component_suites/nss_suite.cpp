/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "../framework/test_framework.h"
#include "../framework/vk_test_utils.h"

#include <FidelityFX/host/backends/vk/vk_wrapper.h>
#include <FidelityFX/host/ffx_nss.h>
#include <ffx_api/ffx_api.h>
#include <ffx_api/ffx_framegeneration.h>
#include <ffx_api/ffx_nss.h>
#include "ffx_nss_jitter_analysis.h"
#include "ffx_nss_private.h"
#include "../../ffx-api/src/backends.h"

#include <array>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

static constexpr const char* ffxLogComponentName()
{
    return "NSSUnitTest";
}

namespace
{
    static_assert(sizeof(void*) == 8);
    static_assert(FFX_API_NSS_CONTEXT_FLAG_LOW_DYNAMIC_RANGE == (1u << 1));
    static_assert(FFX_API_NSS_CONTEXT_FLAG_DISABLE_16BIT == (1u << 5));
    static_assert(FFX_API_NSS_CONTEXT_FLAG_PRE_PROCESS_COMPUTE == (1u << 7));
    static_assert(FFX_API_NSS_CONTEXT_FLAG_POST_PROCESS_COMPUTE == (1u << 8));
    static_assert(FFX_API_NSS_CONTEXT_FLAG_COMPACT_INPUTS == (1u << 11));
    static_assert(FFX_NSS_CONTEXT_FLAG_COMPACT_INPUTS == (1u << 11));
    static_assert(FFX_NSS_PASS_COMPACT_PREPARE == 7);
    static_assert(FFX_NSS_PASS_COUNT == 8);

    static_assert(FFX_API_FG_CONTEXT_FLAG_WARP_COMPUTE == (1u << 5));
    static_assert(FFX_API_FG_CONTEXT_FLAG_FILL_HOLES_COMPUTE == (1u << 6));
    static_assert(FFX_API_FG_CONTEXT_FLAG_PRE_PROCESS_COMPUTE == (1u << 7));
    static_assert(FFX_API_FG_CONTEXT_FLAG_POSTPROCESS_COMPUTE == (1u << 8));
    static_assert(FFX_API_FG_CONTEXT_FLAG_DEBUG_VIEW_COMPUTE == (1u << 9));
    static_assert(FFX_API_FG_CONTEXT_FLAG_MV_HINTS_COMPUTE == (1u << 11));
    static_assert(FFX_API_FG_CONTEXT_FLAG_DISABLE_16BIT == (1u << 20));
    static_assert(FFX_API_FG_CONTEXT_FLAG_ALL_STAGES_COMPUTE == 0x3e0u);
    static_assert(sizeof(ffxApiCreateContextDescFrameGeneration) == 120);
    static_assert(alignof(ffxApiCreateContextDescFrameGeneration) == 8);
    static_assert(offsetof(ffxApiCreateContextDescFrameGeneration, mvDepthSize) == 112);
    static_assert(sizeof(ffxApiDispatchDescFrameGeneration) == 280);
    static_assert(alignof(ffxApiDispatchDescFrameGeneration) == 8);
    static_assert(offsetof(ffxApiDispatchDescFrameGeneration, frameID) == 272);
    static_assert(sizeof(ffxApiCreateContextDescNss) == 56);
    static_assert(alignof(ffxApiCreateContextDescNss) == 8);
    static_assert(offsetof(ffxApiCreateContextDescNss, qualityMode) == 48);
    static_assert(sizeof(ffxApiDispatchDescNss) == 432);
    static_assert(alignof(ffxApiDispatchDescNss) == 8);
    static_assert(offsetof(ffxApiDispatchDescNss, exposureTexture) == 304);
    static_assert(offsetof(ffxApiDispatchDescNss, motionVectorScale) == 352);
    static_assert(offsetof(ffxApiDispatchDescNss, debugViewMode) == 424);
    static_assert(sizeof(VkFunctionTable) == 904);
    static_assert(alignof(VkFunctionTable) == 8);
    static_assert(offsetof(VkFunctionTable, vkGetPhysicalDeviceFormatProperties) == 896);
    static_assert(alignof(FfxDeviceCapabilities) == 4);
    static_assert(offsetof(FfxDeviceCapabilities, fragmentStoresAndAtomicsSupported) == 26);
    static_assert(offsetof(FfxDeviceCapabilities, r11g11b10StorageImageSupported) == 27);
    static_assert(offsetof(FfxDeviceCapabilities, supportedOutputGridSizes) == 28);
    static_assert(sizeof(FfxDeviceCapabilities) == 52);
    static_assert(sizeof(FfxNssDispatchDescription) == 920);
    static_assert(alignof(FfxNssDispatchDescription) == 8);
    static_assert(offsetof(FfxNssDispatchDescription, exposure) == 644);
    static_assert(offsetof(FfxNssDispatchDescription, exposureTexture) == 648);
    static_assert(offsetof(FfxNssDispatchDescription, motionVectorScale) == 768);
    static_assert(offsetof(FfxNssDispatchDescription, frameTimeDelta) == 776);
    static_assert(offsetof(FfxNssDispatchDescription, flags) == 784);
    static_assert(offsetof(FfxNssDispatchDescription, debugViews) == 792);
    static_assert(offsetof(FfxNssDispatchDescription, debugViewMode) == 912);
    static_assert(sizeof(FfxApiPrerequisiteResult) == 8);
    static_assert(offsetof(FfxApiPrerequisiteResult, reasons) == 4);
    static_assert(sizeof(ffxApiQueryDescNssPrerequisites) == 24);
    static_assert(offsetof(ffxApiQueryDescNssPrerequisites, pOutResult) == 16);
    static_assert(sizeof(ffxQueryBackendVKPrerequisitesDesc) == 48);
    static_assert(offsetof(ffxQueryBackendVKPrerequisitesDesc, vkInstance) == 16);

    ffxApiHeader MakeApiHeader(const ffxStructType_t type)
    {
        ffxApiHeader header{};
        header.type = type;
        return header;
    }

    std::vector<std::string> diagnosticMessages;

    void ApiMessageSink(uint32_t, const char*)
    {
    }

    void CaptureApiMessage(uint32_t, const char* message)
    {
        diagnosticMessages.emplace_back(message);
    }

    bool CheckNssShaderCapabilities(const unit_test::vk::VulkanContext& vkContext,
                                    const uint32_t                      flags,
                                    const FfxApiNssShaderQualityMode    qualityMode,
                                    std::string&                        unavailableReason)
    {
        const auto& features = vkContext.enabledFeatures;
        if (!features.tensors || !features.dataGraph)
        {
            return true;
        }

        const bool preProcessUsesCompute  = (flags & FFX_API_NSS_CONTEXT_FLAG_PRE_PROCESS_COMPUTE) != 0;
        const bool postProcessUsesCompute = (flags & FFX_API_NSS_CONTEXT_FLAG_POST_PROCESS_COMPUTE) != 0;
        if (!unit_test::vk::CheckCommonNeuralShaderCapabilities(vkContext, preProcessUsesCompute, postProcessUsesCompute, unavailableReason))
        {
            return false;
        }

        const bool useFp16 = (flags & FFX_API_NSS_CONTEXT_FLAG_DISABLE_16BIT) == 0 && features.fp16Supported;
        // Balanced and Performance postprocess permutations emit OpCapability Int16 (i16vec4) even when FP16 is disabled.
        if ((useFp16 || qualityMode != FFX_API_NSS_SHADER_QUALITY_MODE_QUALITY) && !features.shaderInt16)
        {
            unavailableReason = "shaderInt16 is unavailable on the selected Vulkan device";
            return false;
        }
        if (preProcessUsesCompute && !features.shaderStorageImageExtendedFormats)
        {
            unavailableReason = "shaderStorageImageExtendedFormats is unavailable on the selected Vulkan device";
            return false;
        }
        return true;
    }

    ffxReturnCode_t CreateNssContext(unit_test::vk::VulkanContext&    vkContext,
                                     const uint32_t                   flags,
                                     const FfxApiNssShaderQualityMode qualityMode,
                                     const uint32_t                   renderWidth,
                                     const uint32_t                   renderHeight,
                                     const uint32_t                   upscaleWidth,
                                     const uint32_t                   upscaleHeight,
                                     ffxContext&                      outContext,
                                     ffxApiMessage                    message = ApiMessageSink)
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

        ffxApiCreateContextDescNss createDesc{};
        createDesc.header.type           = FFX_API_CREATE_CONTEXT_DESC_TYPE_NSS;
        createDesc.header.pNext          = reinterpret_cast<ffxApiHeader*>(&backendDesc);
        createDesc.flags                 = flags;
        createDesc.maxRenderSize.width   = renderWidth;
        createDesc.maxRenderSize.height  = renderHeight;
        createDesc.maxUpscaleSize.width  = upscaleWidth;
        createDesc.maxUpscaleSize.height = upscaleHeight;
        createDesc.fpMessage             = message;
        createDesc.qualityMode           = qualityMode;

        return ffxCreateContext(&outContext, &createDesc.header, nullptr);
    }

    void DestroyContextIfNeeded(ffxContext& context)
    {
        if (context)
        {
            ffxDestroyContext(&context, nullptr);
        }
    }

    std::array<float, 2> ProjectJitteredPoint(const std::array<float, 3>& point, FfxFloatCoords2D jitter, FfxDimensions2D extent)
    {
        // Independently apply perspective projection jitter, then viewport conversion.
        const float clipW = -point[2];
        const float clipX = point[0] + (2.0f * jitter.x / extent.width) * point[2];
        const float clipY = point[1] + (2.0f * jitter.y / extent.height) * point[2];
        return {(clipX / clipW + 1.0f) * extent.width * 0.5f, (clipY / clipW + 1.0f) * extent.height * 0.5f};
    }

    struct CancellationScene
    {
        unit_test::vk::VulkanContext&       vk;
        ffxContext                          context = nullptr;
        unit_test::vk::Image                color{}, depth{}, motion{};
        std::array<unit_test::vk::Image, 2> output{};
        unit_test::vk::Image                debugView{};
        std::string                         error;
        bool                                postProcessUsesCompute = false;

        explicit CancellationScene(unit_test::vk::VulkanContext& device)
            : vk(device)
        {
        }

        ~CancellationScene()
        {
            DestroyContextIfNeeded(context);
            for (auto& image : output)
                unit_test::vk::DestroyImage(vk, image);
            unit_test::vk::DestroyImage(vk, debugView);
            unit_test::vk::DestroyImage(vk, motion);
            unit_test::vk::DestroyImage(vk, depth);
            unit_test::vk::DestroyImage(vk, color);
        }

        bool Initialize(uint32_t flags, FfxApiNssShaderQualityMode quality, FfxDimensions2D render, FfxDimensions2D upscale)
        {
            postProcessUsesCompute = (flags & FFX_API_NSS_CONTEXT_FLAG_POST_PROCESS_COMPUTE) != 0;
            const auto result      = CreateNssContext(vk, flags, quality, render.width, render.height, upscale.width, upscale.height, context);
            if (result != FFX_API_RETURN_OK)
            {
                error = "NSS cancellation context creation failed: " + std::to_string(result);
                return false;
            }

            constexpr VkImageUsageFlags renderedInputUsage =
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            constexpr VkImageUsageFlags motionUsage      = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            const VkImageUsageFlags     outputImageUsage = unit_test::vk::GetOutputImageUsageFlags(postProcessUsesCompute);
            if (!unit_test::vk::CreateImage2D(vk, render.width, render.height, VK_FORMAT_B10G11R11_UFLOAT_PACK32, renderedInputUsage, color, &error) ||
                !unit_test::vk::CreateImage2D(vk, render.width, render.height, VK_FORMAT_R32_SFLOAT, renderedInputUsage, depth, &error) ||
                !unit_test::vk::CreateImage2D(vk, render.width, render.height, VK_FORMAT_R16G16_SFLOAT, motionUsage, motion, &error))
                return false;
            for (auto& image : output)
            {
                if (!unit_test::vk::CreateImage2D(vk, upscale.width, upscale.height, VK_FORMAT_B10G11R11_UFLOAT_PACK32, outputImageUsage, image, &error) ||
                    !unit_test::vk::ClearImage(vk, image, {0, 0, 0, 0}, &error))
                    return false;
            }
            if (!unit_test::vk::CreateImage2D(vk, upscale.width, upscale.height, VK_FORMAT_B10G11R11_UFLOAT_PACK32, outputImageUsage, debugView, &error) ||
                !unit_test::vk::ClearImage(vk, debugView, {0, 0, 0, 0}, &error))
                return false;
            // The color edge and matching depth discontinuity exercise temporal/disocclusion paths.
            return unit_test::vk::RenderTriangle(vk, color, &error) && unit_test::vk::RenderTriangle(vk, depth, &error);
        }

        bool Dispatch(uint32_t                    frame,
                      FfxFloatCoords2D            jitter,
                      FfxFloatCoords2D            scale,
                      const std::array<float, 2>& rawMotion,
                      bool                        reset,
                      std::vector<uint8_t>&       pixels,
                      bool                        readOutput      = false,
                      unit_test::vk::Image*       exposureTexture = nullptr,
                      float                       scalarExposure  = 1.0f)
        {
            if (!unit_test::vk::ClearImage(vk, motion, {rawMotion[0], rawMotion[1], 0, 0}, &error))
                return false;
            VkCommandBuffer commands = VK_NULL_HANDLE;
            if (!unit_test::vk::BeginCommandBuffer(vk, commands, &error))
                return false;

            auto&                 current  = output[frame % 2];
            auto&                 previous = output[(frame + 1) % 2];
            ffxApiDispatchDescNss desc{};
            desc.header.type            = FFX_API_DISPATCH_DESC_TYPE_NSS;
            desc.commandList            = commands;
            desc.color                  = unit_test::vk::PrepareApiInputImageResource(commands, color);
            desc.depth                  = unit_test::vk::PrepareApiInputImageResource(commands, depth);
            desc.motionVectors          = unit_test::vk::PrepareApiInputImageResource(commands, motion);
            desc.output                 = unit_test::vk::PrepareApiOutputImageResource(commands, current, postProcessUsesCompute);
            desc.outputTm1              = unit_test::vk::PrepareApiInputImageResource(commands, previous);
            desc.renderSize             = {color.createInfo.extent.width, color.createInfo.extent.height};
            desc.upscaleSize            = {current.createInfo.extent.width, current.createInfo.extent.height};
            desc.jitterOffset           = {jitter.x, jitter.y};
            desc.motionVectorScale      = {scale.x, scale.y};
            desc.cameraNear             = 0.1f;
            desc.cameraFar              = 1000.0f;
            desc.cameraFovAngleVertical = 1.2f;
            desc.exposure               = scalarExposure;
            if (exposureTexture)
                desc.exposureTexture = unit_test::vk::PrepareApiInputImageResource(commands, *exposureTexture);
            desc.frameTimeDelta = 16.6f;
            desc.reset          = reset;
            // Jitter tests compare the quantized motion feature; exposure tests use the output.
            desc.flags           = readOutput ? 0 : FFX_API_NSS_DISPATCH_FLAG_DRAW_DEBUG_VIEW;
            desc.debugViews      = unit_test::vk::PrepareApiOutputImageResource(commands, debugView, postProcessUsesCompute);
            desc.debugViewMode   = NSS_DEBUG_VIEW_MODE_TENSOR_MOTION_DETECTOR;
            const auto result    = ffxDispatch(&context, &desc.header);
            const bool submitted = unit_test::vk::SubmitCommandBuffer(vk, commands, &error);
            if (result != FFX_API_RETURN_OK)
            {
                error = "NSS cancellation dispatch failed: " + std::to_string(result);
                return false;
            }
            return submitted && unit_test::vk::ReadbackColorImage(vk, readOutput ? current : debugView, pixels, &error);
        }
    };

    float DecodeUnsignedFloat(uint32_t bits, uint32_t mantissaBits)
    {
        const uint32_t exponent = bits >> mantissaBits;
        const uint32_t mantissa = bits & ((1u << mantissaBits) - 1u);
        if (exponent == 31)
            return std::numeric_limits<float>::quiet_NaN();
        return std::ldexp(static_cast<float>(mantissa + (exponent == 0 ? 0u : 1u << mantissaBits)),
                          (exponent == 0 ? -14 : static_cast<int>(exponent) - 15) - static_cast<int>(mantissaBits));
    }

    bool ComparePackedHdrPixels(const std::vector<uint8_t>& reference, const std::vector<uint8_t>& actual, bool& equivalent)
    {
        UNIT_TEST_CHECK(!reference.empty() && reference.size() == actual.size() && reference.size() % 4 == 0);
        equivalent = true;
        for (size_t i = 0; i < reference.size(); i += 4)
        {
            uint32_t expectedBits = 0, actualBits = 0;
            std::memcpy(&expectedBits, reference.data() + i, 4);
            std::memcpy(&actualBits, actual.data() + i, 4);
            for (uint32_t channel = 0; channel < 3; ++channel)
            {
                const uint32_t mantissa        = channel == 2 ? 5 : 6;
                const uint32_t shift           = channel * 11;
                const uint32_t mask            = (1u << (mantissa + 5)) - 1u;
                const uint32_t expectedChannel = (expectedBits >> shift) & mask;
                const uint32_t actualChannel   = (actualBits >> shift) & mask;
                const float    expected        = DecodeUnsignedFloat(expectedChannel, mantissa);
                const float    value           = DecodeUnsignedFloat(actualChannel, mantissa);
                UNIT_TEST_CHECK(std::isfinite(expected) && std::isfinite(value));
                const float absoluteDifference = std::fabs(expected - value);
                const int   exponent           = std::max(1, static_cast<int>(expectedChannel >> mantissa));
                const float tolerance          = std::ldexp(1.0f, exponent - 15 - static_cast<int>(mantissa));
                equivalent &= absoluteDifference <= tolerance;
            }
        }
        return true;
    }

    float Halton(uint32_t index, uint32_t base)
    {
        float result   = 0.0f;
        float fraction = 1.0f / static_cast<float>(base);
        while (index != 0)
        {
            result += static_cast<float>(index % base) * fraction;
            index /= base;
            fraction /= static_cast<float>(base);
        }
        return result;
    }

    std::vector<NssJitterSample> ValidSequence(uint32_t count)
    {
        std::vector<NssJitterSample> samples;
        samples.reserve(count);
        for (uint32_t index = 1; index <= count; ++index)
        {
            samples.push_back({Halton(index, 2) - 0.5f, Halton(index, 3) - 0.5f});
        }
        return samples;
    }

    constexpr std::array<NssJitterSample, 32> kNearZeroJitterCycle = {
        {{-0.0000034722f, -0.0000007716f}, {0.0000040509f, -0.0000054012f},  {-0.0000005787f, 0.0000064300f},
         {0.0000017361f, 0.0000018004f},   {-0.0000028935f, -0.0000028292f}, {0.0000028935f, 0.0000048868f},
         {-0.0000017361f, 0.0000002572f},  {0.0000005787f, -0.0000043724f},  {-0.0000040509f, 0.0000033436f},
         {0.0000043403f, -0.0000012860f},  {-0.0000002894f, -0.0000059156f}, {0.0000020255f, 0.0000059156f},
         {-0.0000026042f, 0.0000012860f},  {0.0000031829f, -0.0000033436f},  {-0.0000014468f, 0.0000043724f},
         {0.0000008681f, -0.0000002572f},  {-0.0000037616f, -0.0000048868f}, {0.0000037616f, 0.0000028292f},
         {-0.0000008681f, -0.0000018004f}, {0.0000014468f, -0.0000064300f},  {-0.0000031829f, 0.0000067730f},
         {0.0000026042f, 0.0000021433f},   {-0.0000020255f, -0.0000024863f}, {0.0000002894f, 0.0000052298f},
         {-0.0000043403f, 0.0000006001f},  {0.0000044850f, -0.0000040295f},  {0.0f, 0.0000023148f},
         {0.0000023148f, -0.0000023148f},  {-0.0000023148f, 0.0000054012f},  {0.0000034722f, 0.0000007716f},
         {-0.0000011574f, -0.0000038580f}, {0.0000011574f, 0.0000038580f}}};
}  // namespace

UNIT_TEST_CASE(nss_api, entry_point_contracts)
{
    ffxContext context = reinterpret_cast<ffxContext>(static_cast<uintptr_t>(0x1));
    // Creating a context requires a descriptor.
    UNIT_TEST_CHECK(ffxCreateContext(&context, nullptr, nullptr) == FFX_API_RETURN_ERROR_PARAMETER);

    ffxCreateContextDescHeader createHeader = MakeApiHeader(0xE0000001u);
    // Creating a context requires a valid output pointer.
    UNIT_TEST_CHECK(ffxCreateContext(nullptr, &createHeader, nullptr) == FFX_API_RETURN_ERROR_PARAMETER);

    context      = reinterpret_cast<ffxContext>(static_cast<uintptr_t>(0x1));
    createHeader = MakeApiHeader(0xE0000002u);
    // An unsupported create descriptor must not resolve to a provider.
    UNIT_TEST_CHECK(ffxCreateContext(&context, &createHeader, nullptr) == FFX_API_RETURN_NO_PROVIDER);
    // Failed provider lookup must clear a previously non-null output handle.
    UNIT_TEST_CHECK(context == nullptr);

    ffxApiHeader cycleExtension = MakeApiHeader(0xE0000006u);
    createHeader                = MakeApiHeader(0xE0000007u);
    createHeader.pNext          = &cycleExtension;
    cycleExtension.pNext        = &cycleExtension;
    context                     = reinterpret_cast<ffxContext>(static_cast<uintptr_t>(0x1));
    UNIT_TEST_CHECK(ffxCreateContext(&context, &createHeader, nullptr) == FFX_API_RETURN_ERROR_PARAMETER);
    UNIT_TEST_CHECK(context == nullptr);

    ffxQueryDescHeader cyclicQuery = MakeApiHeader(0xE0000008u);
    cyclicQuery.pNext              = &cycleExtension;
    cycleExtension.pNext           = &cyclicQuery;
    UNIT_TEST_CHECK(ffxQuery(nullptr, &cyclicQuery) == FFX_API_RETURN_ERROR_PARAMETER);

    std::array<ffxApiHeader, 65> chain{};
    for (size_t index = 0; index < chain.size(); ++index)
    {
        chain[index] = MakeApiHeader(0xE0000010u);
        if (index > 0)
        {
            chain[index - 1].pNext = &chain[index];
        }
    }
    chain[63].pNext = nullptr;
    UNIT_TEST_CHECK(ffxQuery(nullptr, &chain[0]) == FFX_API_RETURN_NO_PROVIDER);
    chain[63].pNext = &chain[64];
    UNIT_TEST_CHECK(ffxQuery(nullptr, &chain[0]) == FFX_API_RETURN_ERROR_PARAMETER);

    std::array<ffxOverrideVersion, 2> overrides{};
    overrides[0].header.type        = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    overrides[1].header.type        = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    ffxQueryDescHeader versionQuery = MakeApiHeader(0xE0000011u);
    versionQuery.pNext              = &overrides[0].header;
    UNIT_TEST_CHECK(ffxQuery(nullptr, &versionQuery) == FFX_API_RETURN_NO_PROVIDER);
    overrides[0].header.pNext = &overrides[1].header;
    UNIT_TEST_CHECK(ffxQuery(nullptr, &versionQuery) == FFX_API_RETURN_ERROR_PARAMETER);

    context = nullptr;
    // Destroy rejects a pointer to a null context handle.
    UNIT_TEST_CHECK(ffxDestroyContext(&context, nullptr) == FFX_API_RETURN_ERROR_PARAMETER);

    ffxConfigureDescHeader configureHeader = MakeApiHeader(0xE0000003u);
    // Configure rejects a null context handle.
    UNIT_TEST_CHECK(ffxConfigure(&context, &configureHeader) == FFX_API_RETURN_ERROR_PARAMETER);

    // Query rejects a missing descriptor.
    UNIT_TEST_CHECK(ffxQuery(nullptr, nullptr) == FFX_API_RETURN_ERROR_PARAMETER);

    ffxQueryDescHeader queryHeader = MakeApiHeader(FFX_API_QUERY_DESC_TYPE_GET_VERSIONS);
    // A context-bound query rejects a pointer to a null context handle.
    UNIT_TEST_CHECK(ffxQuery(&context, &queryHeader) == FFX_API_RETURN_ERROR_PARAMETER);

    ffxDispatchDescHeader dispatchHeader = MakeApiHeader(0xE0000004u);
    // Dispatch rejects a null context handle.
    UNIT_TEST_CHECK(ffxDispatch(&context, &dispatchHeader) == FFX_API_RETURN_ERROR_PARAMETER);

    queryHeader = MakeApiHeader(0xE0000005u);
    // A context-free query with an unsupported descriptor has no provider.
    UNIT_TEST_CHECK(ffxQuery(nullptr, &queryHeader) == FFX_API_RETURN_NO_PROVIDER);

    // Track outstanding allocations made through the provider callbacks.
    struct AllocationState
    {
        size_t live             = 0;
        size_t total            = 0;
        size_t failOnAllocation = 0;
    };

    const auto makeCallbacks = [](AllocationState& state) {
        ffxAllocationCallbacks callbacks{};
        callbacks.pUserData = &state;
        callbacks.alloc     = [](void* userData, uint64_t size) -> void* {
            if (size > std::numeric_limits<size_t>::max())
            {
                return nullptr;
            }
            auto& allocState = *static_cast<AllocationState*>(userData);
            if (allocState.failOnAllocation > 0 && allocState.total + 1 == allocState.failOnAllocation)
            {
                return nullptr;
            }
            void* memory = std::malloc(static_cast<size_t>(size));
            if (memory)
            {
                ++allocState.live;
                ++allocState.total;
            }
            return memory;
        };
        callbacks.dealloc = [](void* userData, void* memory) {
            if (memory)
            {
                auto& allocState = *static_cast<AllocationState*>(userData);
                if (allocState.live > 0)
                {
                    --allocState.live;
                }
            }
            std::free(memory);
        };
        return callbacks;
    };

    struct FakeNssBackend
    {
        FfxErrorCode             createBackendContextResult  = FFX_OK;
        FfxErrorCode             getDeviceCapabilitiesResult = FFX_OK;
        uint32_t                 failCreateResourceCall      = 0;
        uint32_t                 failCreatePipelineCall      = 0;
        uint32_t                 createResourceCalls         = 0;
        uint32_t                 createPipelineCalls         = 0;
        uint32_t                 activeBackendContexts       = 0;
        uint32_t                 activeResources             = 0;
        uint32_t                 activePipelines             = 0;
        uint32_t                 nextEffectContextId         = 1;
        FfxDeviceCapabilities    capabilities{};
        FfxSurfaceFormat         preparedMotionFormat = FFX_SURFACE_FORMAT_UNKNOWN;
        std::vector<FfxResource> resources            = {FfxResource{}};

        FakeNssBackend()
        {
            capabilities.maximumSupportedShaderModel       = FFX_SHADER_MODEL_6_6;
            capabilities.fp16Supported                     = true;
            capabilities.tensorSupported                   = true;
            capabilities.computeSupportTensor              = true;
            capabilities.fragmentSupportTensor             = true;
            capabilities.dataGraphSupported                = true;
            capabilities.fragmentStoresAndAtomicsSupported = true;
            capabilities.r11g11b10StorageImageSupported    = true;
        }

        static FakeNssBackend& From(FfxInterface* backendInterface)
        {
            return *static_cast<FakeNssBackend*>(backendInterface->device);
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

        static FfxErrorCode DestroyBackendContext(FfxInterface* backendInterface, FfxUInt32)
        {
            auto& backend = From(backendInterface);
            if (backend.activeBackendContexts > 0)
            {
                --backend.activeBackendContexts;
            }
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

        static FfxErrorCode SetMessageCallback(FfxInterface*, FfxLogMessageCallback)
        {
            return FFX_OK;
        }

        static FfxErrorCode CreateResource(FfxInterface*                       backendInterface,
                                           const FfxCreateResourceDescription* description,
                                           FfxUInt32,
                                           FfxResourceInternal* outResource)
        {
            auto& backend = From(backendInterface);
            ++backend.createResourceCalls;
            if (backend.failCreateResourceCall > 0 && backend.createResourceCalls == backend.failCreateResourceCall)
            {
                return FFX_ERROR_BACKEND_API_ERROR;
            }
            if (!description || !outResource)
            {
                return FFX_ERROR_INVALID_POINTER;
            }
            FfxResource created{};
            created.resource           = reinterpret_cast<void*>(static_cast<uintptr_t>(backend.resources.size()));
            created.description        = description->resourceDescription;
            created.state              = description->initialState;
            outResource->internalIndex = static_cast<int32_t>(backend.resources.size());
            backend.resources.push_back(created);
            if (description->id == FFX_NSS_RESOURCE_IDENTIFIER_PREPARED_MOTION)
            {
                backend.preparedMotionFormat = description->resourceDescription.format;
            }
            ++backend.activeResources;
            return FFX_OK;
        }

        static FfxErrorCode DestroyResource(FfxInterface* backendInterface, FfxResourceInternal resource, FfxUInt32)
        {
            auto& backend = From(backendInterface);
            if (resource.internalIndex > 0 && static_cast<size_t>(resource.internalIndex) < backend.resources.size() &&
                backend.resources[resource.internalIndex].resource != nullptr)
            {
                backend.resources[resource.internalIndex].resource = nullptr;
                if (backend.activeResources > 0)
                {
                    --backend.activeResources;
                }
            }
            return FFX_OK;
        }

        static FfxErrorCode CreatePipeline(FfxInterface* backendInterface, FfxPipelineState* outPipeline)
        {
            auto& backend = From(backendInterface);
            ++backend.createPipelineCalls;
            if (backend.failCreatePipelineCall > 0 && backend.createPipelineCalls == backend.failCreatePipelineCall)
            {
                return FFX_ERROR_BACKEND_API_ERROR;
            }
            if (!outPipeline)
            {
                return FFX_ERROR_INVALID_POINTER;
            }
            *outPipeline          = {};
            outPipeline->pipeline = reinterpret_cast<FfxPipeline>(static_cast<uintptr_t>(backend.createPipelineCalls));
            ++backend.activePipelines;
            return FFX_OK;
        }

        static FfxErrorCode CreateComputePipeline(
            FfxInterface* backendInterface, FfxEffect, FfxPass, uint32_t, const FfxPipelineDescription*, FfxUInt32, FfxPipelineState* outPipeline)
        {
            return CreatePipeline(backendInterface, outPipeline);
        }

        static FfxErrorCode CreateGraphicsPipeline(
            FfxInterface* backendInterface, FfxEffect, FfxPass, uint32_t, const FfxPipelineDescription*, FfxUInt32, FfxPipelineState* outPipeline)
        {
            return CreatePipeline(backendInterface, outPipeline);
        }

        static FfxErrorCode CreateDataGraphPipeline(FfxInterface* backendInterface,
                                                    FfxEffect,
                                                    FfxPass,
                                                    uint32_t,
                                                    const FfxPipelineDescription*,
                                                    FfxUInt32,
                                                    FfxUInt32,
                                                    FfxUInt32,
                                                    FfxPipelineState* outPipeline)
        {
            return CreatePipeline(backendInterface, outPipeline);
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
            return FFX_OK;
        }

        static FfxErrorCode RegisterResource(FfxInterface*, const FfxResource*, FfxUInt32, FfxResourceInternal* outResource)
        {
            if (outResource)
            {
                outResource->internalIndex = 1;
            }
            return FFX_OK;
        }

        static FfxErrorCode UnregisterResources(FfxInterface*, FfxCommandList, FfxUInt32)
        {
            return FFX_OK;
        }

        static FfxErrorCode StageConstantBufferData(FfxInterface*, void*, FfxUInt32, FfxConstantBuffer*)
        {
            return FFX_OK;
        }

        static FfxErrorCode ScheduleGpuJob(FfxInterface*, const FfxGpuJobDescription*)
        {
            return FFX_OK;
        }

        static FfxErrorCode ExecuteGpuJobs(FfxInterface*, FfxCommandList, FfxUInt32)
        {
            return FFX_OK;
        }

        ffxCreateBackendTestDesc MakeBackendDesc()
        {
            ffxCreateBackendTestDesc backendDesc{};
            backendDesc.header.type                                    = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_TEST;
            backendDesc.backendInterface.device                        = this;
            backendDesc.backendInterface.fpCreateBackendContext        = &CreateBackendContext;
            backendDesc.backendInterface.fpDestroyBackendContext       = &DestroyBackendContext;
            backendDesc.backendInterface.fpGetDeviceCapabilities       = &GetDeviceCapabilities;
            backendDesc.backendInterface.fpSetMessageCallback          = &SetMessageCallback;
            backendDesc.backendInterface.fpCreateResource              = &CreateResource;
            backendDesc.backendInterface.fpDestroyResource             = &DestroyResource;
            backendDesc.backendInterface.fpCreateComputePipeline       = &CreateComputePipeline;
            backendDesc.backendInterface.fpCreateGraphicsPipeline      = &CreateGraphicsPipeline;
            backendDesc.backendInterface.fpCreateDataGraphPipeline     = &CreateDataGraphPipeline;
            backendDesc.backendInterface.fpDestroyPipeline             = &DestroyPipeline;
            backendDesc.backendInterface.fpRegisterResource            = &RegisterResource;
            backendDesc.backendInterface.fpUnregisterResources         = &UnregisterResources;
            backendDesc.backendInterface.fpStageConstantBufferDataFunc = &StageConstantBufferData;
            backendDesc.backendInterface.fpScheduleGpuJob              = &ScheduleGpuJob;
            backendDesc.backendInterface.fpExecuteGpuJobs              = &ExecuteGpuJobs;
            return backendDesc;
        }
    };

    struct RollbackCase
    {
        const char*     name;
        bool            attachBackend;
        bool            duplicateBackend;
        size_t          failOnAllocation;
        uint32_t        renderWidth;
        FfxErrorCode    createBackendContextResult;
        FfxErrorCode    getDeviceCapabilitiesResult;
        bool            tensorSupported;
        uint32_t        failCreateResourceCall;
        uint32_t        failCreatePipelineCall;
        ffxReturnCode_t expectedResult;
    };

    const std::array<RollbackCase, 9> rollbackCases = {{
        {"missing backend", false, false, 0, 96, FFX_OK, FFX_OK, true, 0, 0, FFX_API_RETURN_ERROR},
        {"duplicate backend", true, true, 0, 96, FFX_OK, FFX_OK, true, 0, 0, FFX_API_RETURN_ERROR},
        {"provider allocation failure", true, false, 1, 96, FFX_OK, FFX_OK, true, 0, 0, FFX_API_RETURN_ERROR_MEMORY},
        {"invalid render width", true, false, 0, 2, FFX_OK, FFX_OK, true, 0, 0, FFX_API_RETURN_ERROR_PARAMETER},
        {"backend context failure",
         true,
         false,
         0,
         96,
         static_cast<FfxErrorCode>(FFX_ERROR_BACKEND_API_ERROR),
         FFX_OK,
         true,
         0,
         0,
         FFX_API_RETURN_ERROR_RUNTIME_ERROR},
        {"device capabilities query failure",
         true,
         false,
         0,
         96,
         FFX_OK,
         static_cast<FfxErrorCode>(FFX_ERROR_BACKEND_API_ERROR),
         true,
         0,
         0,
         FFX_API_RETURN_ERROR_RUNTIME_ERROR},
        {"unsupported neural capability", true, false, 0, 96, FFX_OK, FFX_OK, false, 0, 0, FFX_API_RETURN_ERROR_RUNTIME_ERROR},
        {"partial resource creation failure", true, false, 0, 96, FFX_OK, FFX_OK, true, 3, 0, FFX_API_RETURN_ERROR_RUNTIME_ERROR},
        {"partial pipeline creation failure", true, false, 0, 96, FFX_OK, FFX_OK, true, 0, 2, FFX_API_RETURN_ERROR_RUNTIME_ERROR},
    }};

    std::string failures;
    for (const RollbackCase& testCase : rollbackCases)
    {
        AllocationState allocState{};
        allocState.failOnAllocation      = testCase.failOnAllocation;
        ffxAllocationCallbacks allocator = makeCallbacks(allocState);

        FakeNssBackend backend{};
        backend.createBackendContextResult   = testCase.createBackendContextResult;
        backend.getDeviceCapabilitiesResult  = testCase.getDeviceCapabilitiesResult;
        backend.capabilities.tensorSupported = testCase.tensorSupported;
        backend.failCreateResourceCall       = testCase.failCreateResourceCall;
        backend.failCreatePipelineCall       = testCase.failCreatePipelineCall;

        auto backendDesc          = backend.MakeBackendDesc();
        auto duplicateBackendDesc = backend.MakeBackendDesc();
        if (testCase.duplicateBackend)
        {
            backendDesc.header.pNext = &duplicateBackendDesc.header;
        }

        ffxApiCreateContextDescNss description{};
        description.header.type    = FFX_API_CREATE_CONTEXT_DESC_TYPE_NSS;
        description.header.pNext   = testCase.attachBackend ? &backendDesc.header : nullptr;
        description.flags          = FFX_API_NSS_CONTEXT_FLAG_QUANTIZED;
        description.maxRenderSize  = {testCase.renderWidth, 96};
        description.maxUpscaleSize = {192, 192};
        context                    = reinterpret_cast<ffxContext>(static_cast<uintptr_t>(0x1));

        const ffxReturnCode_t result = ffxCreateContext(&context, &description.header, &allocator);
        if (result != testCase.expectedResult || context != nullptr || allocState.live != 0 || backend.activeBackendContexts != 0 ||
            backend.activeResources != 0 || backend.activePipelines != 0)
        {
            if (!failures.empty())
            {
                failures += "; ";
            }
            failures += testCase.name;
        }
    }
    if (!failures.empty())
    {
        UNIT_TEST_FAIL("NSS failed-creation rollback cases failed: " + failures);
    }

    struct CompactCreateCase
    {
        bool                       fp16Supported;
        uint32_t                   flags;
        FfxSurfaceFormat           expectedMotionFormat;
        ffxReturnCode_t            expectedResult;
        FfxApiNssShaderQualityMode quality         = FFX_API_NSS_SHADER_QUALITY_MODE_BALANCED;
        bool                       fragmentAtomics = true;
    };
    const std::array<CompactCreateCase, 5> compactCases = {{
        {true, 0, FFX_SURFACE_FORMAT_R16G16_FLOAT, FFX_API_RETURN_OK},
        {true, FFX_API_NSS_CONTEXT_FLAG_DISABLE_16BIT, FFX_SURFACE_FORMAT_R32G32_FLOAT, FFX_API_RETURN_OK},
        {false, 0, FFX_SURFACE_FORMAT_R32G32_FLOAT, FFX_API_RETURN_OK},
        {true, 0, FFX_SURFACE_FORMAT_UNKNOWN, FFX_API_RETURN_ERROR_PARAMETER, FFX_API_NSS_SHADER_QUALITY_MODE_QUALITY},
        {true, 0, FFX_SURFACE_FORMAT_UNKNOWN, FFX_API_RETURN_ERROR_PARAMETER, FFX_API_NSS_SHADER_QUALITY_MODE_BALANCED, false},
    }};
    for (const auto& testCase : compactCases)
    {
        FakeNssBackend backend{};
        backend.capabilities.fp16Supported                     = testCase.fp16Supported;
        backend.capabilities.fragmentStoresAndAtomicsSupported = testCase.fragmentAtomics;
        auto                       backendDesc                 = backend.MakeBackendDesc();
        ffxApiCreateContextDescNss description{};
        description.header.type    = FFX_API_CREATE_CONTEXT_DESC_TYPE_NSS;
        description.header.pNext   = &backendDesc.header;
        description.flags          = FFX_API_NSS_CONTEXT_FLAG_QUANTIZED | FFX_API_NSS_CONTEXT_FLAG_COMPACT_INPUTS | testCase.flags;
        description.qualityMode    = testCase.quality;
        description.maxRenderSize  = {96, 96};
        description.maxUpscaleSize = {192, 192};
        context                    = nullptr;
        UNIT_TEST_CHECK(ffxCreateContext(&context, &description.header, nullptr) == testCase.expectedResult);
        UNIT_TEST_CHECK((context != nullptr) == (testCase.expectedResult == FFX_API_RETURN_OK));
        if (context)
            UNIT_TEST_CHECK(ffxDestroyContext(&context, nullptr) == FFX_API_RETURN_OK);
        UNIT_TEST_CHECK(backend.preparedMotionFormat == testCase.expectedMotionFormat);
        UNIT_TEST_CHECK(backend.activeBackendContexts == 0 && backend.activeResources == 0 && backend.activePipelines == 0);
    }

#if NSS_ENABLE_COMPUTE_JOB_STAGES
    for (const bool compact : {false, true})
    {
        FakeNssBackend backend{};
        auto           backendDesc                            = backend.MakeBackendDesc();
        backendDesc.backendInterface.fpCreateGraphicsPipeline = nullptr;
        ffxApiCreateContextDescNss description{};
        description.header.type  = FFX_API_CREATE_CONTEXT_DESC_TYPE_NSS;
        description.header.pNext = &backendDesc.header;
        description.flags = FFX_API_NSS_CONTEXT_FLAG_QUANTIZED | FFX_API_NSS_CONTEXT_FLAG_PRE_PROCESS_COMPUTE | FFX_API_NSS_CONTEXT_FLAG_POST_PROCESS_COMPUTE |
                            (compact ? FFX_API_NSS_CONTEXT_FLAG_COMPACT_INPUTS : 0u);
        description.qualityMode    = FFX_API_NSS_SHADER_QUALITY_MODE_BALANCED;
        description.maxRenderSize  = {96, 96};
        description.maxUpscaleSize = {192, 192};
        context                    = nullptr;

        const auto result = ffxCreateContext(&context, &description.header, nullptr);
        if (compact)
        {
            UNIT_TEST_CHECK(result == FFX_API_RETURN_ERROR_RUNTIME_ERROR && context == nullptr);
            UNIT_TEST_CHECK(backend.nextEffectContextId == 1 && backend.createResourceCalls == 0 && backend.createPipelineCalls == 0);
        }
        else
        {
            UNIT_TEST_CHECK(result == FFX_API_RETURN_OK && context != nullptr);
            UNIT_TEST_CHECK(ffxDestroyContext(&context, nullptr) == FFX_API_RETURN_OK);
        }
        UNIT_TEST_CHECK(backend.activeBackendContexts == 0 && backend.activeResources == 0 && backend.activePipelines == 0);
    }
#endif

    // Successful fake-backend creation must retain ownership until ffxDestroyContext releases all resources and allocations.
    {
        AllocationState        allocState{};
        ffxAllocationCallbacks allocator = makeCallbacks(allocState);
        FakeNssBackend         backend{};
        auto                   backendDesc = backend.MakeBackendDesc();

        ffxApiCreateContextDescNss description{};
        description.header.type    = FFX_API_CREATE_CONTEXT_DESC_TYPE_NSS;
        description.header.pNext   = &backendDesc.header;
        description.flags          = FFX_API_NSS_CONTEXT_FLAG_QUANTIZED;
        description.maxRenderSize  = {96, 96};
        description.maxUpscaleSize = {192, 192};
        description.fpMessage      = CaptureApiMessage;
        context                    = nullptr;

#if !NSS_ENABLE_COMPUTE_JOB_STAGES
        constexpr uint32_t pre              = FFX_API_NSS_CONTEXT_FLAG_PRE_PROCESS_COMPUTE;
        constexpr uint32_t post             = FFX_API_NSS_CONTEXT_FLAG_POST_PROCESS_COMPUTE;
        const auto         initialContextId = backend.nextEffectContextId;
        for (const auto flags : {pre, post, pre | post})
        {
            description.flags = FFX_API_NSS_CONTEXT_FLAG_QUANTIZED | flags;
            diagnosticMessages.clear();
            UNIT_TEST_CHECK(ffxCreateContext(&context, &description.header, &allocator) == FFX_API_RETURN_ERROR_PARAMETER);
            UNIT_TEST_CHECK(context == nullptr && allocState.total == 0);
            UNIT_TEST_CHECK(std::any_of(diagnosticMessages.begin(), diagnosticMessages.end(), [](const std::string& message) {
                return message.find("NSS_ENABLE_COMPUTE_JOB_STAGES=ON") != std::string::npos;
            }));
        }
        description.flags = FFX_API_NSS_CONTEXT_FLAG_QUANTIZED;
        UNIT_TEST_CHECK(backend.nextEffectContextId == initialContextId && backend.createResourceCalls == 0 && backend.createPipelineCalls == 0);
#endif

        ffxApiHeader unexpectedExtension = MakeApiHeader(FFX_API_QUERY_DESC_TYPE_NSS_GETJITTEROFFSET);
        backendDesc.header.pNext         = &unexpectedExtension;
        diagnosticMessages.clear();

        UNIT_TEST_CHECK(ffxCreateContext(&context, &description.header, &allocator) == FFX_API_RETURN_OK);
        UNIT_TEST_CHECK(context != nullptr && allocState.live > 0);
        UNIT_TEST_CHECK(backend.activeBackendContexts == 1 && backend.activeResources > 0 && backend.activePipelines > 0);

        const bool hasUnexpectedExtensionWarning = std::any_of(diagnosticMessages.begin(), diagnosticMessages.end(), [](const std::string& message) {
            return message.find("unexpected extension") != std::string::npos;
        });
#ifdef FFXAPI_VALIDATION
        UNIT_TEST_CHECK(hasUnexpectedExtensionWarning);
#else
        UNIT_TEST_CHECK(!hasUnexpectedExtensionWarning);
#endif

        ffxApiHeader cyclicExtension  = MakeApiHeader(0xE0000012u);
        cyclicExtension.pNext         = &cyclicExtension;
        ffxApiHeader cyclicDescriptor = MakeApiHeader(0xE0000013u);
        cyclicDescriptor.pNext        = &cyclicExtension;
        diagnosticMessages.clear();
        UNIT_TEST_CHECK(ffxConfigure(&context, &cyclicDescriptor) == FFX_API_RETURN_ERROR_PARAMETER);
        UNIT_TEST_CHECK(ffxDispatch(&context, &cyclicDescriptor) == FFX_API_RETURN_ERROR_PARAMETER);
        UNIT_TEST_CHECK(diagnosticMessages.empty());

#if !NSS_ENABLE_DEBUG_VIEW
        ffxApiDispatchDescNss debugDispatch{};
        debugDispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_NSS;
        debugDispatch.flags       = FFX_API_NSS_DISPATCH_FLAG_DRAW_DEBUG_VIEW;
        UNIT_TEST_CHECK(ffxDispatch(&context, &debugDispatch.header) == FFX_API_RETURN_ERROR_PARAMETER);
        UNIT_TEST_CHECK(!diagnosticMessages.empty() && diagnosticMessages.back().find("NSS_ENABLE_DEBUG_VIEW=OFF") != std::string::npos);
#endif

        UNIT_TEST_CHECK(ffxDestroyContext(&context, &allocator) == FFX_API_RETURN_OK);
        UNIT_TEST_CHECK(context == nullptr && allocState.live == 0);
        UNIT_TEST_CHECK(backend.activeBackendContexts == 0 && backend.activeResources == 0 && backend.activePipelines == 0);
    }
    return true;
}

UNIT_TEST_CASE(nss_api, jitter_cancellation_projection_and_history)
{
    NssConstants              constants{};
    FfxNssDispatchDescription params{};
    params.renderSize                                        = {128, 64};
    const std::array<float, 3>                currentPoint   = {0.125f, -0.25f, -2.0f};
    const std::array<std::array<float, 3>, 2> previousPoints = {currentPoint, {0.25f, -0.125f, -2.0f}};
    const FfxFloatCoords2D                    previousJitter = {-0.375f, 0.25f};
    const FfxFloatCoords2D                    currentJitter  = {0.375f, -0.25f};
    params.jitterOffset                                      = previousJitter;
    UpdateNssJitterConstants(constants, params, true, true);
    UNIT_TEST_CHECK(constants._JitterCancellation[0] == 0 && constants._JitterCancellation[1] == 0);
    params.jitterOffset = currentJitter;
    UpdateNssJitterConstants(constants, params, false, true);

    const std::array<FfxFloatCoords2D, 5> scales = {{{1, 1}, {128, 64}, {-128, -64}, {128, -64}, {64, -32}}};
    for (const auto& previousPoint : previousPoints)
    {
        const auto previous           = ProjectJitteredPoint(previousPoint, previousJitter, params.renderSize);
        const auto current            = ProjectJitteredPoint(currentPoint, currentJitter, params.renderSize);
        const auto unjitteredPrevious = ProjectJitteredPoint(previousPoint, {0, 0}, params.renderSize);
        const auto unjitteredCurrent  = ProjectJitteredPoint(currentPoint, {0, 0}, params.renderSize);
        for (const auto& scale : scales)
        {
            const float rawMotion[] = {(previous[0] - current[0]) / scale.x, (previous[1] - current[1]) / scale.y};
            UNIT_TEST_CHECK(std::fabs(rawMotion[0] * scale.x - constants._JitterCancellation[0] - (unjitteredPrevious[0] - unjitteredCurrent[0])) < 0.00001f);
            UNIT_TEST_CHECK(std::fabs(rawMotion[1] * scale.y - constants._JitterCancellation[1] - (unjitteredPrevious[1] - unjitteredCurrent[1])) < 0.00001f);
        }
    }

    UNIT_TEST_CHECK(constants._JitterOffsetTm1[2] == previousJitter.x / 128);
    UNIT_TEST_CHECK(constants._JitterOffset[3] == currentJitter.y / 64);
    UpdateNssJitterConstants(constants, params, false, true);
    UNIT_TEST_CHECK(constants._JitterCancellation[0] == 0 && constants._JitterCancellation[1] == 0);
    params.jitterOffset = previousJitter;
    UpdateNssJitterConstants(constants, params, false, false);
    UNIT_TEST_CHECK(constants._JitterCancellation[0] == 0 && constants._JitterCancellation[1] == 0);
    params.jitterOffset = currentJitter;
    UpdateNssJitterConstants(constants, params, true, true);
    UNIT_TEST_CHECK(constants._JitterCancellation[0] == 0 && constants._JitterCancellation[1] == 0);
    UNIT_TEST_CHECK(constants._JitterOffsetTm1[0] == currentJitter.x && constants._JitterOffsetTm1[1] == currentJitter.y);
    params.jitterOffset = previousJitter;
    UpdateNssJitterConstants(constants, params, false, true);
    UNIT_TEST_CHECK(constants._JitterCancellation[0] == -0.75f && constants._JitterCancellation[1] == 0.5f);
    return true;
}

UNIT_TEST_CASE(nss_api, jitter_cancellation_matches_pre_cancelled_motion_feature)
{
#if NSS_ENABLE_DEBUG_VIEW
    struct Device
    {
        unit_test::vk::VulkanContext context{};
        ~Device()
        {
            unit_test::vk::DestroyVulkanContext(context);
        }
    } device;
    std::string error;
    if (!unit_test::vk::InitializeVulkanContext(device.context, &error))
        UNIT_TEST_FAIL(error);
    const bool computePostProcessSupported = unit_test::vk::SupportsR11G11B10StorageImage(device.context);

    struct Variant
    {
        FfxApiNssShaderQualityMode quality;
        uint32_t                   flags;
        FfxDimensions2D            upscale;
        FfxFloatCoords2D           motionScale;
    };
    const std::array<Variant, 3>          variants     = {{
        {FFX_API_NSS_SHADER_QUALITY_MODE_QUALITY, 0, {256, 128}, {1, 1}},
        {FFX_API_NSS_SHADER_QUALITY_MODE_BALANCED,
         FFX_API_NSS_CONTEXT_FLAG_LOW_DYNAMIC_RANGE | FFX_API_NSS_CONTEXT_FLAG_MANAGE_HISTORY |
             (NSS_ENABLE_COMPUTE_JOB_STAGES ? FFX_API_NSS_CONTEXT_FLAG_PRE_PROCESS_COMPUTE | FFX_API_NSS_CONTEXT_FLAG_POST_PROCESS_COMPUTE : 0u),
         {192, 96},
         {128, -64}},
        {FFX_API_NSS_SHADER_QUALITY_MODE_PERFORMANCE, 0, {256, 128}, {-128, -64}},
    }};
    constexpr FfxDimensions2D             render       = {128, 64};
    const std::array<FfxFloatCoords2D, 5> jitters      = {{{-0.375f, 0.25f}, {0.375f, -0.25f}, {-0.125f, 0.375f}, {0.375f, -0.125f}, {-0.25f, 0.25f}}};
    const std::array<float, 3>            currentPoint = {0, 0, -1};
    // Use a (2, -1) render-pixel base motion so the motion feature exceeds its subpixel cutoff.
    const std::array<float, 3> previousPoint = {0.03125f, -0.03125f, -1};
    for (const auto& variant : variants)
    {
        if ((variant.flags & FFX_API_NSS_CONTEXT_FLAG_POST_PROCESS_COMPUTE) && !computePostProcessSupported)
        {
            unit_test::MarkTestSkipped("R11G11B10 storage-image support is unavailable; the NSS compute jitter-cancellation variant was not executed");
            continue;
        }
        std::string unavailableReason;
        if (!CheckNssShaderCapabilities(device.context, FFX_API_NSS_CONTEXT_FLAG_QUANTIZED | variant.flags, variant.quality, unavailableReason))
        {
            unit_test::MarkTestSkipped(unavailableReason);
            continue;
        }

        std::array<std::vector<uint8_t>, 5> reference;
        bool                                negativeControlDiffers = false;
        // The contexts use de-jittered motion, jitter cancellation, and a disabled-cancellation negative control.
        for (uint32_t run = 0; run < 3; ++run)
        {
            CancellationScene scene(device.context);
            const uint32_t    flags =
                FFX_API_NSS_CONTEXT_FLAG_QUANTIZED | variant.flags | (run == 1 ? FFX_API_NSS_CONTEXT_FLAG_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION : 0);
            if (!scene.Initialize(flags, variant.quality, render, variant.upscale))
                UNIT_TEST_FAIL(scene.error);
            for (uint32_t frame = 0; frame < jitters.size(); ++frame)
            {
                const bool           reset = frame == 0 || frame == 3;
                std::array<float, 2> rawMotion{};
                if (!reset)
                {
                    const bool useUnjitteredMotion = run == 0;
                    const auto current             = ProjectJitteredPoint(currentPoint, useUnjitteredMotion ? FfxFloatCoords2D{0, 0} : jitters[frame], render);
                    const auto previous = ProjectJitteredPoint(previousPoint, useUnjitteredMotion ? FfxFloatCoords2D{0, 0} : jitters[frame - 1], render);
                    rawMotion           = {(previous[0] - current[0]) / variant.motionScale.x, (previous[1] - current[1]) / variant.motionScale.y};
                }
                std::vector<uint8_t> pixels;
                if (!scene.Dispatch(frame, jitters[frame], variant.motionScale, rawMotion, reset, pixels))
                    UNIT_TEST_FAIL(scene.error);
                if (run == 0)
                    reference[frame] = std::move(pixels);
                else
                {
                    bool equivalent = false;
                    UNIT_TEST_CHECK(ComparePackedHdrPixels(reference[frame], pixels, equivalent));
                    if (run == 1 && !equivalent)
                        UNIT_TEST_FAIL("Jitter cancellation motion feature differs from pre-cancelled motion: quality=" + std::to_string(variant.quality) +
                                       ", frame=" + std::to_string(frame));
                    if (run == 2 && !reset)
                        negativeControlDiffers |= !equivalent;
                }
            }
        }
        UNIT_TEST_CHECK(negativeControlDiffers);
    }
    return true;
#else
    UNIT_TEST_SKIP("NSS_ENABLE_DEBUG_VIEW=OFF disables debug view readback required by this test");
#endif
}

UNIT_TEST_CASE(nss_api, exposure_specialization_texture_and_ldr)
{
    struct Device
    {
        unit_test::vk::VulkanContext context{};
        unit_test::vk::Image         exposure{};
        ~Device()
        {
            unit_test::vk::DestroyImage(context, exposure);
            unit_test::vk::DestroyVulkanContext(context);
        }
    } device;
    std::string error;
    if (!unit_test::vk::InitializeVulkanContext(device.context, &error) ||
        !unit_test::vk::CreateImage2D(
            device.context, 1, 1, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, device.exposure, &error) ||
        !unit_test::vk::ClearImage(device.context, device.exposure, {4.0f, 0, 0, 0}, &error))
        UNIT_TEST_FAIL(error);

    struct ExposureMode
    {
        uint32_t flags;
        float    scalar;
    };
    enum : size_t
    {
        HdrScalar,
        HdrTexture,
        LdrScalar,
        LdrTexture,
        HdrMatchingScalar
    };
    constexpr uint32_t                    computeStages = FFX_API_NSS_CONTEXT_FLAG_PRE_PROCESS_COMPUTE | FFX_API_NSS_CONTEXT_FLAG_POST_PROCESS_COMPUTE;
    const std::array<ExposureMode, 5>     modes         = {{{0u, 1.0f},
                                                {FFX_API_NSS_CONTEXT_FLAG_EXPOSURE_TEXTURE, 1.0f},
                                                {FFX_API_NSS_CONTEXT_FLAG_LOW_DYNAMIC_RANGE, 1.0f},
                                                {FFX_API_NSS_CONTEXT_FLAG_LOW_DYNAMIC_RANGE | FFX_API_NSS_CONTEXT_FLAG_EXPOSURE_TEXTURE, 1.0f},
                                                {0u, 4.0f}}};
    const std::array<FfxFloatCoords2D, 2> jitters       = {{{-0.375f, 0.25f}, {0.375f, -0.25f}}};
    for (uint32_t stages : {0u, computeStages})
    {
        if (stages && !NSS_ENABLE_COMPUTE_JOB_STAGES)
            continue;
        if (stages && !unit_test::vk::SupportsR11G11B10StorageImage(device.context))
        {
            unit_test::MarkTestSkipped("R11G11B10 storage-image support is unavailable; the NSS compute exposure variant was not executed");
            continue;
        }
        std::string unavailableReason;
        if (!CheckNssShaderCapabilities(
                device.context, FFX_API_NSS_CONTEXT_FLAG_QUANTIZED | stages, FFX_API_NSS_SHADER_QUALITY_MODE_QUALITY, unavailableReason))
        {
            unit_test::MarkTestSkipped(unavailableReason);
            continue;
        }
        std::array<std::array<std::vector<uint8_t>, 2>, 5> pixels;
        for (size_t mode = 0; mode < modes.size(); ++mode)
        {
            CancellationScene scene(device.context);
            if (!scene.Initialize(
                    FFX_API_NSS_CONTEXT_FLAG_QUANTIZED | stages | modes[mode].flags, FFX_API_NSS_SHADER_QUALITY_MODE_QUALITY, {96, 96}, {192, 192}))
                UNIT_TEST_FAIL(scene.error);
            for (uint32_t frame = 0; frame < jitters.size(); ++frame)
            {
                auto* exposure = (modes[mode].flags & FFX_API_NSS_CONTEXT_FLAG_EXPOSURE_TEXTURE) ? &device.exposure : nullptr;
                if (!scene.Dispatch(frame, jitters[frame], {96, 96}, {0.005f, -0.002f}, frame == 0, pixels[mode][frame], true, exposure, modes[mode].scalar))
                    UNIT_TEST_FAIL(scene.error);
            }
        }
        bool hdrDiffers = false;
        for (size_t frame = 0; frame < jitters.size(); ++frame)
        {
            bool equivalent = false;
            UNIT_TEST_CHECK(ComparePackedHdrPixels(pixels[HdrScalar][frame], pixels[HdrTexture][frame], equivalent));
            hdrDiffers |= !equivalent;
            UNIT_TEST_CHECK(ComparePackedHdrPixels(pixels[HdrMatchingScalar][frame], pixels[HdrTexture][frame], equivalent) && equivalent);
            UNIT_TEST_CHECK(ComparePackedHdrPixels(pixels[LdrScalar][frame], pixels[LdrTexture][frame], equivalent) && equivalent);
        }
        UNIT_TEST_CHECK(hdrDiffers);
    }
    return true;
}

UNIT_TEST_CASE(nss_api, query_jitter_without_context)
{
    int32_t phaseCount = 0;

    ffxApiQueryDescNssGetJitterPhaseCount phaseQuery{};
    phaseQuery.header.type    = FFX_API_QUERY_DESC_TYPE_NSS_GETJITTERPHASECOUNT;
    phaseQuery.header.pNext   = nullptr;
    phaseQuery.renderWidth    = 960;
    phaseQuery.displayWidth   = 1920;
    phaseQuery.pOutPhaseCount = &phaseCount;
    UNIT_TEST_CHECK(ffxQuery(nullptr, &phaseQuery.header) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(phaseCount > 0);

    float                             jitterX = 0.0f;
    float                             jitterY = 0.0f;
    ffxApiQueryDescNssGetJitterOffset jitterQuery{};
    jitterQuery.header.type  = FFX_API_QUERY_DESC_TYPE_NSS_GETJITTEROFFSET;
    jitterQuery.header.pNext = nullptr;
    jitterQuery.index        = 1;
    jitterQuery.phaseCount   = phaseCount;
    jitterQuery.pOutX        = &jitterX;
    jitterQuery.pOutY        = &jitterY;
    UNIT_TEST_CHECK(ffxQuery(nullptr, &jitterQuery.header) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(jitterX != 0.0f || jitterY != 0.0f);
    return true;
}

UNIT_TEST_CASE(nss_api, create_destroy_with_flag_variants)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    struct Variant
    {
        uint32_t                   flags;
        FfxApiNssShaderQualityMode quality;
    };

    const std::vector<Variant> variants = {
        {FFX_API_NSS_CONTEXT_FLAG_QUANTIZED, FFX_API_NSS_SHADER_QUALITY_MODE_QUALITY},
        {FFX_API_NSS_CONTEXT_FLAG_QUANTIZED | FFX_API_NSS_CONTEXT_FLAG_MANAGE_HISTORY | FFX_API_NSS_CONTEXT_FLAG_DISABLE_16BIT |
             FFX_API_NSS_CONTEXT_FLAG_LOW_DYNAMIC_RANGE |
             (NSS_ENABLE_COMPUTE_JOB_STAGES ? FFX_API_NSS_CONTEXT_FLAG_PRE_PROCESS_COMPUTE | FFX_API_NSS_CONTEXT_FLAG_POST_PROCESS_COMPUTE : 0u),
         FFX_API_NSS_SHADER_QUALITY_MODE_PERFORMANCE}};

    const bool r11g11b10StorageImageSupported = unit_test::vk::SupportsR11G11B10StorageImage(vkContext);

    for (const Variant& variant : variants)
    {
        const bool computePostProcess = (variant.flags & FFX_API_NSS_CONTEXT_FLAG_POST_PROCESS_COMPUTE) != 0;
        if (computePostProcess && !r11g11b10StorageImageSupported)
        {
            ffxContext context      = nullptr;
            const auto createResult = CreateNssContext(vkContext, variant.flags, variant.quality, 96, 96, 192, 192, context);
            UNIT_TEST_CHECK(createResult == FFX_API_RETURN_ERROR_PARAMETER);
            UNIT_TEST_CHECK(context == nullptr);
            continue;
        }
        std::string unavailableReason;
        if (!CheckNssShaderCapabilities(vkContext, variant.flags, variant.quality, unavailableReason))
        {
            unit_test::MarkTestSkipped(unavailableReason);
            continue;
        }
        ffxContext context      = nullptr;
        const auto createResult = CreateNssContext(vkContext, variant.flags, variant.quality, 96, 96, 192, 192, context);
        if (createResult == FFX_API_RETURN_ERROR_RUNTIME_ERROR)
        {
            unit_test::vk::DestroyVulkanContext(vkContext);
            UNIT_TEST_FAIL("NSS context creation is unsupported on this Vulkan device/runtime.");
        }
        UNIT_TEST_CHECK(createResult == FFX_API_RETURN_OK);
        UNIT_TEST_CHECK(ffxDestroyContext(&context, nullptr) == FFX_API_RETURN_OK);
    }

    unit_test::vk::DestroyVulkanContext(vkContext);
    return true;
}

#if !FFX_CAPTURE_ENABLED
UNIT_TEST_CASE(nss_api, capture_descriptors_rejected_when_capture_disabled)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    constexpr uint32_t                   kCaptureDisabledFlags   = FFX_API_NSS_CONTEXT_FLAG_QUANTIZED;
    constexpr FfxApiNssShaderQualityMode kCaptureDisabledQuality = FFX_API_NSS_SHADER_QUALITY_MODE_QUALITY;
    std::string                          unavailableReason;
    if (!CheckNssShaderCapabilities(vkContext, kCaptureDisabledFlags, kCaptureDisabledQuality, unavailableReason))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_SKIP(unavailableReason);
    }

    ffxContext context      = nullptr;
    const auto createResult = CreateNssContext(vkContext, kCaptureDisabledFlags, kCaptureDisabledQuality, 96, 96, 192, 192, context);
    if (createResult == FFX_API_RETURN_ERROR_RUNTIME_ERROR)
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("NSS context creation is unsupported on this Vulkan device/runtime.");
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

UNIT_TEST_CASE(nss_api, logging_flags_and_failures_survive_the_provider)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    constexpr uint32_t                   kLoggingFlags   = FFX_API_NSS_CONTEXT_FLAG_QUANTIZED | FFX_API_NSS_CONTEXT_FLAG_MANAGE_HISTORY;
    constexpr FfxApiNssShaderQualityMode kLoggingQuality = FFX_API_NSS_SHADER_QUALITY_MODE_BALANCED;
    std::string                          unavailableReason;
    if (!CheckNssShaderCapabilities(vkContext, kLoggingFlags, kLoggingQuality, unavailableReason))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_SKIP(unavailableReason);
    }

    diagnosticMessages.clear();
    ffxContext context      = nullptr;
    const auto createResult = CreateNssContext(vkContext, kLoggingFlags, kLoggingQuality, 96, 96, 192, 192, context, CaptureApiMessage);
    if (createResult != FFX_API_RETURN_OK)
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_FAIL("NSS diagnostic integration requires a supported device or ML emulation layer.");
    }

    const auto countMessages = [](const char* text) {
        return std::count_if(
            diagnosticMessages.begin(), diagnosticMessages.end(), [text](const std::string& message) { return message.find(text) != std::string::npos; });
    };
    ffxApiDispatchDescNss dispatch{};
    dispatch.header.type       = FFX_API_DISPATCH_DESC_TYPE_NSS;
    const auto firstResult     = ffxDispatch(&context, &dispatch.header);
    const auto repeatedResult  = ffxDispatch(&context, &dispatch.header);
    const auto quietErrorCount = countMessages("event=dispatch_error");
    const auto quietFrameCount = countMessages("event=dispatch_begin");
    dispatch.flags             = FFX_API_NSS_DISPATCH_FLAG_ENABLE_DEBUG_CHECKING;
    const auto verboseResult   = ffxDispatch(&context, &dispatch.header);
    const auto destroyResult   = ffxDestroyContext(&context, nullptr);
    unit_test::vk::DestroyVulkanContext(vkContext);

    UNIT_TEST_CHECK(firstResult == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
    UNIT_TEST_CHECK(repeatedResult == firstResult && verboseResult == firstResult);
    UNIT_TEST_CHECK(quietErrorCount == 1 && quietFrameCount == 0);
    UNIT_TEST_CHECK(countMessages("event=dispatch_error") == 2);
    UNIT_TEST_CHECK(countMessages("event=dispatch_begin") == 1);
    UNIT_TEST_CHECK(countMessages("event=context_create") == 1);
    UNIT_TEST_CHECK(countMessages("event=context_destroy") == 1);
    UNIT_TEST_CHECK(destroyResult == FFX_API_RETURN_OK && context == nullptr);
    return true;
}

UNIT_TEST_CASE(nss_api, dispatch_triangle_upscale_changes_output_pixels)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL(std::string("Vulkan unavailable: ") + errorMessage);
    }

    constexpr uint32_t                   kRenderWidth            = 128;
    constexpr uint32_t                   kRenderHeight           = 128;
    constexpr uint32_t                   kUpscaleWidth           = 256;
    constexpr uint32_t                   kUpscaleHeight          = 256;
    constexpr uint32_t                   kContextFlags           = FFX_API_NSS_CONTEXT_FLAG_QUANTIZED | FFX_API_NSS_CONTEXT_FLAG_MANAGE_HISTORY;
    constexpr FfxApiNssShaderQualityMode kQualityMode            = FFX_API_NSS_SHADER_QUALITY_MODE_QUALITY;
    constexpr bool                       kPostProcessUsesCompute = (kContextFlags & FFX_API_NSS_CONTEXT_FLAG_POST_PROCESS_COMPUTE) != 0;

    if (kPostProcessUsesCompute && !unit_test::vk::SupportsR11G11B10StorageImage(vkContext))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_SKIP("R11G11B10 storage-image support is unavailable on the selected Vulkan device");
    }
    std::string unavailableReason;
    if (!CheckNssShaderCapabilities(vkContext, kContextFlags, kQualityMode, unavailableReason))
    {
        unit_test::vk::DestroyVulkanContext(vkContext);
        UNIT_TEST_SKIP(unavailableReason);
    }

    ffxContext      context = nullptr;
    std::string     failureReason;
    ffxReturnCode_t createResult =
        CreateNssContext(vkContext, kContextFlags, kQualityMode, kRenderWidth, kRenderHeight, kUpscaleWidth, kUpscaleHeight, context);
    if (createResult != FFX_API_RETURN_OK)
    {
        failureReason = "CreateNssContext failed: code=" + std::to_string(static_cast<int>(createResult));
    }

    unit_test::vk::Image colorImage{};
    unit_test::vk::Image depthImage{};
    unit_test::vk::Image motionImage{};
    unit_test::vk::Image outputImage{};
    unit_test::vk::Image outputTm1Image{};

    bool success         = false;
    bool hasVisibleInput = false;
    if (failureReason.empty())
    {
        do
        {
            if (!unit_test::vk::CreateImage2D(
                    vkContext,
                    kRenderWidth,
                    kRenderHeight,
                    VK_FORMAT_B10G11R11_UFLOAT_PACK32,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    colorImage,
                    &errorMessage))
            {
                failureReason = "CreateImage2D(color) failed: " + errorMessage;
                break;
            }
            if (!unit_test::vk::CreateImage2D(vkContext,
                                              kRenderWidth,
                                              kRenderHeight,
                                              VK_FORMAT_R32_SFLOAT,
                                              VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                              depthImage,
                                              &errorMessage))
            {
                failureReason = "CreateImage2D(depth) failed: " + errorMessage;
                break;
            }
            if (!unit_test::vk::CreateImage2D(vkContext,
                                              kRenderWidth,
                                              kRenderHeight,
                                              VK_FORMAT_R16G16_SFLOAT,
                                              VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                              motionImage,
                                              &errorMessage))
            {
                failureReason = "CreateImage2D(motion) failed: " + errorMessage;
                break;
            }
            const VkImageUsageFlags outputUsageFlags = unit_test::vk::GetOutputImageUsageFlags(kPostProcessUsesCompute);
            if (!unit_test::vk::CreateImage2D(
                    vkContext, kUpscaleWidth, kUpscaleHeight, VK_FORMAT_B10G11R11_UFLOAT_PACK32, outputUsageFlags, outputImage, &errorMessage))
            {
                failureReason = "CreateImage2D(output) failed: " + errorMessage;
                break;
            }
            if (!unit_test::vk::CreateImage2D(vkContext,
                                              kUpscaleWidth,
                                              kUpscaleHeight,
                                              VK_FORMAT_B10G11R11_UFLOAT_PACK32,
                                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                              outputTm1Image,
                                              &errorMessage))
            {
                failureReason = "CreateImage2D(outputTm1) failed: " + errorMessage;
                break;
            }

            if (!unit_test::vk::RenderTriangle(vkContext, colorImage, &errorMessage))
            {
                failureReason = "RenderTriangle failed: " + errorMessage;
                break;
            }
            std::vector<uint8_t> inputColorRgba;
            if (!unit_test::vk::ReadbackColorImage(vkContext, colorImage, inputColorRgba, &errorMessage))
            {
                failureReason = "ReadbackColorImage(input color) failed: " + errorMessage;
                break;
            }
            for (size_t i = 0; i + 3 < inputColorRgba.size(); i += 4)
            {
                uint32_t packedPixel = 0;
                std::memcpy(&packedPixel, inputColorRgba.data() + i, sizeof(uint32_t));
                if (packedPixel != 0)
                {
                    hasVisibleInput = true;
                    break;
                }
            }
            if (!hasVisibleInput)
            {
                failureReason = "RenderTriangle produced no visible pixels in NSS input image";
                break;
            }
            if (!unit_test::vk::ClearImage(vkContext, depthImage, {1.0f, 0.0f, 0.0f, 0.0f}, &errorMessage))
            {
                failureReason = "ClearImage(depth) failed: " + errorMessage;
                break;
            }
            if (!unit_test::vk::ClearImage(vkContext, motionImage, {0.0f, 0.0f, 0.0f, 0.0f}, &errorMessage))
            {
                failureReason = "ClearImage(motion) failed: " + errorMessage;
                break;
            }
            if (!unit_test::vk::ClearImage(vkContext, outputImage, {0.0f, 0.0f, 0.0f, 1.0f}, &errorMessage))
            {
                failureReason = "ClearImage(output) failed: " + errorMessage;
                break;
            }
            if (!unit_test::vk::ClearImage(vkContext, outputTm1Image, {0.0f, 0.0f, 0.0f, 1.0f}, &errorMessage))
            {
                failureReason = "ClearImage(outputTm1) failed: " + errorMessage;
                break;
            }

            int32_t                               phaseCount = 1;
            ffxApiQueryDescNssGetJitterPhaseCount phaseQuery{};
            phaseQuery.header.type    = FFX_API_QUERY_DESC_TYPE_NSS_GETJITTERPHASECOUNT;
            phaseQuery.header.pNext   = nullptr;
            phaseQuery.renderWidth    = kRenderWidth;
            phaseQuery.displayWidth   = kUpscaleWidth;
            phaseQuery.pOutPhaseCount = &phaseCount;
            if (ffxQuery(&context, &phaseQuery.header) != FFX_API_RETURN_OK || phaseCount <= 0)
            {
                failureReason = "ffxQuery(NSS_GETJITTERPHASECOUNT) failed";
                break;
            }

            auto dispatchOneFrame = [&](const int32_t jitterIndex, const bool reset) -> bool {
                float                             jitterX = 0.0f;
                float                             jitterY = 0.0f;
                ffxApiQueryDescNssGetJitterOffset jitterQuery{};
                jitterQuery.header.type  = FFX_API_QUERY_DESC_TYPE_NSS_GETJITTEROFFSET;
                jitterQuery.header.pNext = nullptr;
                jitterQuery.index        = jitterIndex;
                jitterQuery.phaseCount   = phaseCount;
                jitterQuery.pOutX        = &jitterX;
                jitterQuery.pOutY        = &jitterY;
                if (ffxQuery(&context, &jitterQuery.header) != FFX_API_RETURN_OK)
                {
                    failureReason = "ffxQuery(NSS_GETJITTEROFFSET) failed";
                    return false;
                }

                VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
                if (!unit_test::vk::BeginCommandBuffer(vkContext, commandBuffer, &errorMessage))
                {
                    failureReason = "BeginCommandBuffer failed: " + errorMessage;
                    return false;
                }

                ffxApiDispatchDescNss dispatchDesc{};
                dispatchDesc.header.type            = FFX_API_DISPATCH_DESC_TYPE_NSS;
                dispatchDesc.header.pNext           = nullptr;
                dispatchDesc.commandList            = commandBuffer;
                dispatchDesc.color                  = unit_test::vk::PrepareApiInputImageResource(commandBuffer, colorImage);
                dispatchDesc.depth                  = unit_test::vk::PrepareApiInputImageResource(commandBuffer, depthImage);
                dispatchDesc.motionVectors          = unit_test::vk::PrepareApiInputImageResource(commandBuffer, motionImage);
                dispatchDesc.output                 = unit_test::vk::PrepareApiOutputImageResource(commandBuffer, outputImage, kPostProcessUsesCompute);
                dispatchDesc.outputTm1              = unit_test::vk::PrepareApiInputImageResource(commandBuffer, outputTm1Image);
                dispatchDesc.jitterOffset           = {jitterX, jitterY};
                dispatchDesc.upscaleSize            = {kUpscaleWidth, kUpscaleHeight};
                dispatchDesc.renderSize             = {kRenderWidth, kRenderHeight};
                dispatchDesc.cameraNear             = 0.1f;
                dispatchDesc.cameraFar              = 1000.0f;
                dispatchDesc.cameraFovAngleVertical = 1.2f;
                dispatchDesc.exposure               = 1.0f;
                dispatchDesc.motionVectorScale      = {static_cast<float>(kRenderWidth), static_cast<float>(kRenderHeight)};
                dispatchDesc.frameTimeDelta         = 16.6f;
                dispatchDesc.reset                  = reset;
                dispatchDesc.flags                  = 0;

                const auto dispatchResult = ffxDispatch(&context, &dispatchDesc.header);
                const bool submitOk       = unit_test::vk::SubmitCommandBuffer(vkContext, commandBuffer, &errorMessage);
                if (dispatchResult != FFX_API_RETURN_OK || !submitOk)
                {
                    failureReason = "ffxDispatch(NSS) or command submission failed";
                    return false;
                }
                return true;
            };

            const int32_t secondJitterIndex = (phaseCount > 1) ? 1 : 0;
            if (!dispatchOneFrame(0, true) || !dispatchOneFrame(secondJitterIndex, false))
            {
                break;
            }

            std::vector<uint8_t> outputRgba;
            if (!unit_test::vk::ReadbackColorImage(vkContext, outputImage, outputRgba, &errorMessage))
            {
                failureReason = "ReadbackColorImage failed: " + errorMessage;
                break;
            }

            bool hasVisibleOutput = false;
            if (outputImage.createInfo.format == VK_FORMAT_B10G11R11_UFLOAT_PACK32)
            {
                for (size_t i = 0; i + 3 < outputRgba.size(); i += 4)
                {
                    uint32_t packedPixel = 0;
                    std::memcpy(&packedPixel, outputRgba.data() + i, sizeof(uint32_t));
                    if (packedPixel != 0)
                    {
                        hasVisibleOutput = true;
                        break;
                    }
                }
            }
            else
            {
                for (size_t i = 0; i + 3 < outputRgba.size(); i += 4)
                {
                    const uint8_t red   = outputRgba[i + 0];
                    const uint8_t green = outputRgba[i + 1];
                    const uint8_t blue  = outputRgba[i + 2];
                    if (red > 8 || green > 8 || blue > 8)
                    {
                        hasVisibleOutput = true;
                        break;
                    }
                }
            }

            if (!hasVisibleOutput)
            {
                failureReason = "dispatch finished but output image remained at clear color";
            }

            success = hasVisibleOutput;
        } while (false);
    }

    unit_test::vk::DestroyImage(vkContext, outputTm1Image);
    unit_test::vk::DestroyImage(vkContext, outputImage);
    unit_test::vk::DestroyImage(vkContext, motionImage);
    unit_test::vk::DestroyImage(vkContext, depthImage);
    unit_test::vk::DestroyImage(vkContext, colorImage);
    DestroyContextIfNeeded(context);
    unit_test::vk::DestroyVulkanContext(vkContext);
    if (!success)
    {
        UNIT_TEST_FAIL(failureReason.empty() ? "NSS dispatch test failed" : failureReason);
    }
    return true;
}

UNIT_TEST_CASE(nss_api, valid_halton_jitter_sequence)
{
    const std::vector<NssJitterSample> samples  = ValidSequence(32);
    const NssJitterAnalysis            analysis = AnalyzeNssJitter(samples.data(), static_cast<uint32_t>(samples.size()), 32);

    UNIT_TEST_CHECK(analysis.sampleCount == 32);
    UNIT_TEST_CHECK(analysis.uniqueCount == 32);
    UNIT_TEST_CHECK(analysis.expectedUniqueCount == 32);
    UNIT_TEST_CHECK(analysis.finite);
    UNIT_TEST_CHECK(analysis.inBounds);
    UNIT_TEST_CHECK(analysis.centered);
    UNIT_TEST_CHECK(analysis.wideSpan);
    UNIT_TEST_CHECK(analysis.quadrants);
    UNIT_TEST_CHECK(analysis.grid);
    UNIT_TEST_CHECK(analysis.discrepancy);
    UNIT_TEST_CHECK(analysis.spacing);
    UNIT_TEST_CHECK(analysis.correlation);
    UNIT_TEST_CHECK(analysis.enoughUnique);
    UNIT_TEST_CHECK(analysis.score == 10);
    UNIT_TEST_CHECK(analysis.failedChecks == 0);
    UNIT_TEST_CHECK(std::isfinite(analysis.xyCorrelation));
    return true;
}

UNIT_TEST_CASE(nss_api, invalid_jitter_sequences_report_failed_checks)
{
    constexpr uint32_t                       sampleCount = 32;
    std::array<NssJitterSample, sampleCount> malformed{}, correlated{}, concentrated{};
    malformed.fill({0.25f, 0.25f});
    malformed[0] = {NAN, 0.0f};
    malformed[1] = {0.75f, 0.0f};
    for (uint32_t index = 0; index < sampleCount; ++index)
    {
        const float coordinate = -0.48f + static_cast<float>(index) * (0.96f / 31.0f);
        correlated[index]      = {coordinate, coordinate};
        concentrated[index]    = {-0.05f + static_cast<float>(index % 8) * (0.10f / 7.0f), -0.05f + static_cast<float>(index / 8) * (0.10f / 3.0f)};
    }

    const struct
    {
        const char*            name;
        const NssJitterSample* samples;
        uint32_t               count;
        bool (*matchesExpectedAnalysis)(const NssJitterAnalysis&);
    } cases[] = {
        {"malformed",
         malformed.data(),
         sampleCount,
         [](const NssJitterAnalysis& result) {
             return !result.finite && !result.inBounds && !result.centered && !result.wideSpan && !result.quadrants && !result.grid && !result.discrepancy &&
                    !result.spacing && !result.enoughUnique;
         }},
        {"empty",
         nullptr,
         0,
         [](const NssJitterAnalysis& result) {
             return result.uniqueCount == 0 && result.failedChecks == 9 && result.score == 1 && !result.inBounds && !result.centered && !result.wideSpan &&
                    !result.quadrants && !result.grid && !result.discrepancy && !result.spacing && !result.correlation && !result.enoughUnique;
         }},
        {"correlated",
         correlated.data(),
         sampleCount,
         [](const NssJitterAnalysis& result) {
             return result.uniqueCount == 32 && result.finite && result.inBounds && result.wideSpan && result.xyCorrelation > 0.75f && !result.correlation;
         }},
        {"concentrated",
         concentrated.data(),
         sampleCount,
         [](const NssJitterAnalysis& result) {
             return result.uniqueCount == 32 && result.finite && result.inBounds && result.spanX < 0.70f && result.spanY < 0.70f && !result.wideSpan;
         }},
        {"near-zero capture",
         kNearZeroJitterCycle.data(),
         static_cast<uint32_t>(kNearZeroJitterCycle.size()),
         [](const NssJitterAnalysis& result) {
             return result.uniqueCount == 32 && result.finite && result.inBounds && result.spanX < 0.00002f && result.spanY < 0.00002f &&
                    std::fabs(result.centroidX) < 0.00001f && std::fabs(result.centroidY) < 0.00001f && !result.wideSpan;
         }},
    };

    std::string failures;
    for (const auto& testCase : cases)
    {
        const auto result = AnalyzeNssJitter(testCase.samples, testCase.count, sampleCount);
        if (result.sampleCount != testCase.count || result.expectedUniqueCount != sampleCount || result.failedChecks == 0 || result.score >= 10 ||
            !testCase.matchesExpectedAnalysis(result))
        {
            failures += std::string(testCase.name) + ": unexpected jitter analysis; ";
        }
    }
    if (!failures.empty())
    {
        UNIT_TEST_FAIL(failures);
    }
    return true;
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization): unit_test AutoRegister macro
UNIT_TEST_CASE(nss_api, query_prerequisites_validates_inputs_and_matches_device)
{
    unit_test::vk::VulkanContext vkContext{};
    std::string                  errorMessage;
    if (!unit_test::vk::InitializeVulkanContext(vkContext, &errorMessage))
    {
        UNIT_TEST_FAIL("Vulkan init failed: " + errorMessage);
    }

    FfxApiPrerequisiteResult           result{};
    ffxQueryBackendVKPrerequisitesDesc vkDesc{};
    vkDesc.header.type           = FFX_API_QUERY_DESC_TYPE_BACKEND_VK_PREREQUISITES;
    vkDesc.vkInstance            = vkContext.instance;
    vkDesc.vkPhysicalDevice      = vkContext.physicalDevice;
    vkDesc.vkGetInstanceProcAddr = vkContext.getInstanceProcAddr;

    ffxApiQueryDescNssPrerequisites query{};
    query.header.type = FFX_API_QUERY_DESC_TYPE_NSS_PREREQUISITES;

    UNIT_TEST_CHECK(ffxQuery(nullptr, &query.header) == FFX_API_RETURN_ERROR_PARAMETER);
    query.pOutResult = &result;
    UNIT_TEST_CHECK(ffxQuery(nullptr, &query.header) == FFX_API_RETURN_ERROR_PARAMETER);

    ffxQueryBackendVKPrerequisitesDesc nullInstDesc = vkDesc;
    nullInstDesc.vkInstance                         = VK_NULL_HANDLE;
    query.header.pNext                              = &nullInstDesc.header;
    UNIT_TEST_CHECK(ffxQuery(nullptr, &query.header) == FFX_API_RETURN_ERROR_PARAMETER);

    query.header.pNext    = &vkDesc.header;
    int        dummyObj   = 0;
    ffxContext nullCtx    = nullptr;
    ffxContext nonNullCtx = &dummyObj;
    UNIT_TEST_CHECK(ffxQuery(&nullCtx, &query.header) == FFX_API_RETURN_ERROR_PARAMETER);
    UNIT_TEST_CHECK(ffxQuery(&nonNullCtx, &query.header) == FFX_API_RETURN_ERROR_PARAMETER);

    ffxQueryBackendVKPrerequisitesDesc duplicateVk = vkDesc;
    vkDesc.header.pNext                            = &duplicateVk.header;
    UNIT_TEST_CHECK(ffxQuery(nullptr, &query.header) == FFX_API_RETURN_ERROR);
    vkDesc.header.pNext = nullptr;

    ffxOverrideVersion versionOverride{};
    versionOverride.header.type  = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    versionOverride.header.pNext = &vkDesc.header;
    query.header.pNext           = &versionOverride.header;

    const ffxReturnCode_t queryRc = ffxQuery(nullptr, &query.header);
    const bool            hasMl   = vkContext.enabledFeatures.tensors && vkContext.enabledFeatures.dataGraph;
    unit_test::vk::DestroyVulkanContext(vkContext);

    UNIT_TEST_CHECK(queryRc == FFX_API_RETURN_OK);
    if (hasMl)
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
