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
//
/*
 * SPDX-FileCopyrightText: Copyright 2025-2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "FidelityFX/host/backends/vk/ffx_hash.h"
#include <FidelityFX/host/backends/vk/ffx_vk.h>
#include <FidelityFX/host/backends/vk/vk_wrapper.h>
#include <FidelityFX/host/ffx_assert.h>
#include <FidelityFX/host/ffx_interface.h>
#include <FidelityFX/host/ffx_util.h>
#include <FidelityFX/gpu/frameinterpolation/ffx_frameinterpolation_shader_specialization.h>
#include <ffx_shader_blobs.h>
#include <ffx_shader_specialization.h>
#include "ffx_logging.h"
#include "ffx_string_utils.h"
#include "ffx_surface_format_utils.h"

#ifdef _WIN32
#if !defined(__UNREAL__)  // Unreal wants to include its own minimal windows .h
#include <windows.h>
#endif  // if !__UNREAL__
#else
#include <codecvt>  // this is deprecated so it's just a fallback solution
#endif
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <utility>
#include <vector>
// For graph shape inference
#include "spirv-tools/libspirv.hpp"
#include "spirv/unified1/spirv.hpp11"

static constexpr const char* ffxLogComponentName()
{
    return "Vulkan";
}

// Solution from mozilla:
//     https://hg-edge.mozilla.org/try/diff/73f0522fdf9cb081fe9f859df3727165848c46cd/gfx/src/X11UndefineNone.h
// The header <X11/X.h> defines "None" as a macro that expands to "0L".
// This is terrible because many enumerations have an enumerator named "None".
// To work around this, we undefine the macro "None", and define a replacement
// macro named "X11None".
#ifdef None
#undef None
#define X11None 0L
#ifdef RevertToNone
#undef RevertToNone
#define RevertToNone (int)X11None
#endif
#endif

#ifdef Success
#undef Success
#endif

namespace
{
    // Type aliases
    using TensorBinding = std::pair<uint32_t, uint32_t>;  // set, binding id

    using DescriptorSetBindingToShapeMap = std::map<TensorBinding, std::vector<int64_t>>;

    // Result structure
    struct ShapeInferenceResults
    {
        bool                           Success;
        DescriptorSetBindingToShapeMap Shapes;
        std::vector<uint32_t>          NewCode;
    };

    // Internal: describe a session-memory object requirement for data-graph pipelines
    struct SessionMemoryObjectRequirement
    {
        VkDataGraphPipelineSessionBindPointARM bindPoint;
        uint32_t                               objectIndex;
        VkMemoryRequirements                   memoryRequirements;
        VkDeviceSize                           offset;
    };

    // Custom deleter for SPIR-V resources
    template <typename T, void (*DeleterFunc)(T*)>
    struct CustomDeleter
    {
        void operator()(T* ptr) const
        {
            if (ptr)
            {
                DeleterFunc(ptr);
            }
        }
    };

    template <typename T, void (*DeleterFunc)(T*)>
    using UniqueSpirvPtr = std::unique_ptr<T, CustomDeleter<T, DeleterFunc>>;

    // Helper function
    uint32_t GetSingleWordOperand(const spv_parsed_instruction_t& instr, int operandIdx)
    {
        //assert(instr.operands[operandIdx].num_words == 1);
        return instr.words[instr.operands[operandIdx].offset];
    }

    DescriptorSetBindingToShapeMap GetInputShapes(const FfxDataGraphBlob& dataGraphBlob, const uint32_t width, const uint32_t height)
    {
        DescriptorSetBindingToShapeMap inputShapes{};
        for (FfxUInt32 i = 0; i < dataGraphBlob.inputTensorNums; ++i)
        {
            const auto           dimSize = dataGraphBlob.inputTensorDimSize[i];
            std::vector<int64_t> currentTensorDimension{};
            currentTensorDimension.push_back(1);  // Batch size is always 1
            bool is_width = false;
            for (FfxUInt32 j = 1; j < dimSize; ++j)
            {
                // If a invalid size is found, it's not static graph.
                auto curSize = dataGraphBlob.inputTensorDims[i][j];

                if (curSize <= 0)
                {
                    // Replace the unknown size with resolution.
                    curSize  = is_width ? width : height;
                    is_width = true;
                }
                currentTensorDimension.push_back(curSize);
            }
            const std::pair<uint32_t, uint32_t> binding{0, dataGraphBlob.inputTensorBindings[i]};  // [set, binding]
            inputShapes.emplace(binding, std::move(currentTensorDimension));
        }
        return inputShapes;
    }

    ShapeInferenceResults RunShapeInference(const uint32_t* code, const uint32_t codeSize, const DescriptorSetBindingToShapeMap& inputShapes)
    {
        UniqueSpirvPtr<spv_optimizer_t, spvOptimizerDestroy> optimizer(spvOptimizerCreate(SPV_ENV_VULKAN_1_3));
        if (!optimizer)
            return {false};

        spvOptimizerSetMessageConsumer(optimizer.get(), [](spv_message_level_t, const char*, const spv_position_t*, const char* message) {});

        UniqueSpirvPtr<spv_optimizer_options_t, spvOptimizerOptionsDestroy> options(spvOptimizerOptionsCreate());
        if (!options)
        {
            return {false};
        }

        std::vector<spv_graph_shape_input> shapeInputs;
        for (const auto& [key, shape] : inputShapes)
        {
            shapeInputs.push_back({key.first, key.second, static_cast<uint32_t>(shape.size()), shape.data()});
        }

        spvOptimizerRegisterGraphShapePass(optimizer.get(), shapeInputs.size(), shapeInputs.data());

        spv_binary_t*                                  rawBinary = nullptr;
        spv_result_t                                   result    = spvOptimizerRun(optimizer.get(), code, codeSize, &rawBinary, options.get());
        UniqueSpirvPtr<spv_binary_t, spvBinaryDestroy> optimizedCode(rawBinary);
        if (result != SPV_SUCCESS)
        {
            return {false};
        }

        UniqueSpirvPtr<spv_context_t, spvContextDestroy> context(spvContextCreate(SPV_ENV_VULKAN_1_3));
        if (!context)
        {
            return {false};
        }

        struct ParsingResultsStruct
        {
            std::vector<spv_parsed_instruction_t>                    ParsedInstructions;
            std::vector<std::vector<spv_parsed_operand_t>>           ParsedOperands;
            std::map<uint32_t, uint32_t>                             IdToInstructionIdx;
            std::map<std::pair<uint32_t, spv::Decoration>, uint32_t> Decorations;
        } parsingResults;

        auto parsingCallback = [](void* userData, const spv_parsed_instruction_t* instr) -> spv_result_t {
            auto& results = *static_cast<ParsingResultsStruct*>(userData);
            results.ParsedInstructions.push_back(*instr);
            results.ParsedOperands.emplace_back(instr->operands, instr->operands + instr->num_operands);
            results.ParsedInstructions.back().operands = results.ParsedOperands.back().data();

            if (instr->result_id)
            {
                results.IdToInstructionIdx[instr->result_id] = static_cast<uint32_t>(results.ParsedInstructions.size()) - 1;
            }

            if (instr->opcode == static_cast<uint16_t>(spv::Op::OpDecorate) && instr->num_operands >= 3)
            {
                auto decoratedId = GetSingleWordOperand(*instr, 0);
                auto kind        = static_cast<spv::Decoration>(GetSingleWordOperand(*instr, 1));
                auto value       = GetSingleWordOperand(*instr, 2);
                if (kind == spv::Decoration::Binding || kind == spv::Decoration::DescriptorSet)
                {
                    results.Decorations[{decoratedId, kind}] = value;
                }
            }
            return SPV_SUCCESS;
        };

        spv_diagnostic_t* rawDiagnostic = nullptr;
        result = spvBinaryParse(context.get(), &parsingResults, optimizedCode->code, optimizedCode->wordCount, nullptr, parsingCallback, &rawDiagnostic);
        UniqueSpirvPtr<spv_diagnostic_t, spvDiagnosticDestroy> diagnostic(rawDiagnostic);
        if (result != SPV_SUCCESS)
        {
            //std::cerr << "spvBinaryParse failed: " << diagnostic->error << std::endl;
            return {false};
        }

        ShapeInferenceResults inferenceResults;
        for (const auto& instr : parsingResults.ParsedInstructions)
        {
            if (instr.opcode != static_cast<uint32_t>(spv::Op::OpVariable))
            {
                continue;
            }

            uint32_t varId      = instr.result_id;
            auto     varDeclIdx = parsingResults.IdToInstructionIdx[varId];
            auto&    varDecl    = parsingResults.ParsedInstructions[varDeclIdx];

            auto ptrTypeDecl  = parsingResults.ParsedInstructions[parsingResults.IdToInstructionIdx[varDecl.type_id]];
            auto tensorTypeId = GetSingleWordOperand(ptrTypeDecl, 2);
            auto tensorDecl   = parsingResults.ParsedInstructions[parsingResults.IdToInstructionIdx[tensorTypeId]];
            if (tensorDecl.opcode != static_cast<uint32_t>(spv::Op::OpTypeTensorARM))
            {
                continue;
            }

            auto shapeId   = GetSingleWordOperand(tensorDecl, 3);
            auto shapeDecl = parsingResults.ParsedInstructions[parsingResults.IdToInstructionIdx[shapeId]];
            if (shapeDecl.opcode != static_cast<uint32_t>(spv::Op::OpConstantComposite))
            {
                continue;
            }

            std::vector<int64_t> shape;
            for (int i = 0; i < shapeDecl.num_operands - 2; ++i)
            {
                auto dimId   = GetSingleWordOperand(shapeDecl, i + 2);
                auto dimDecl = parsingResults.ParsedInstructions[parsingResults.IdToInstructionIdx[dimId]];
                if (dimDecl.opcode != static_cast<uint32_t>(spv::Op::OpConstant))
                {
                    continue;
                }

                shape.push_back(GetSingleWordOperand(dimDecl, 2));
            }

            auto set                                = parsingResults.Decorations[{varId, spv::Decoration::DescriptorSet}];
            auto binding                            = parsingResults.Decorations[{varId, spv::Decoration::Binding}];
            inferenceResults.Shapes[{set, binding}] = std::move(shape);
        }

        inferenceResults.NewCode.assign(optimizedCode->code, optimizedCode->code + optimizedCode->wordCount);
        inferenceResults.Success = true;
        return inferenceResults;
    }

    uint64_t& GetResourceTypeMemoryUsage(FfxEffectMemoryUsage& usage, FfxResourceType type)
    {
        switch (type)
        {
        case FFX_RESOURCE_TYPE_BUFFER:
            return usage.bufferUsageInBytes;
        case FFX_RESOURCE_TYPE_TENSOR:
            return usage.tensorUsageInBytes;
        case FFX_RESOURCE_TYPE_TEXTURE1D:
        case FFX_RESOURCE_TYPE_TEXTURE2D:
        case FFX_RESOURCE_TYPE_TEXTURE_CUBE:
        case FFX_RESOURCE_TYPE_TEXTURE3D:
            return usage.textureUsageInBytes;
        default:
            FFX_ASSERT_MESSAGE(false, "Unsupported resource type for VRAM accounting.");
            return usage.totalUsageInBytes;
        }
    }

    void AddResourceMemoryUsage(FfxEffectMemoryUsage& usage, const FfxResourceDescription& description, uint64_t allocationSize)
    {
        usage.totalUsageInBytes += allocationSize;
        GetResourceTypeMemoryUsage(usage, description.type) += allocationSize;
        if (FFX_CONTAINS_FLAG(description.flags, FFX_RESOURCE_FLAGS_ALIASABLE))
            usage.aliasableUsageInBytes += allocationSize;
    }

    void RemoveResourceMemoryUsage(FfxEffectMemoryUsage& usage, const FfxResourceDescription& description, uint64_t allocationSize)
    {
        FFX_ASSERT(usage.totalUsageInBytes >= allocationSize);
        uint64_t& categoryUsage = GetResourceTypeMemoryUsage(usage, description.type);
        FFX_ASSERT(categoryUsage >= allocationSize);

        usage.totalUsageInBytes -= allocationSize;
        categoryUsage -= allocationSize;
        if (FFX_CONTAINS_FLAG(description.flags, FFX_RESOURCE_FLAGS_ALIASABLE))
        {
            FFX_ASSERT(usage.aliasableUsageInBytes >= allocationSize);
            usage.aliasableUsageInBytes -= allocationSize;
        }
    }

    void AddDataGraphMemoryUsage(FfxEffectMemoryUsage& usage, uint64_t allocationSize)
    {
        usage.totalUsageInBytes += allocationSize;
        usage.dataGraphUsageInBytes += allocationSize;
    }

    void RemoveDataGraphMemoryUsage(FfxEffectMemoryUsage& usage, uint64_t allocationSize)
    {
        FFX_ASSERT(usage.totalUsageInBytes >= allocationSize);
        FFX_ASSERT(usage.dataGraphUsageInBytes >= allocationSize);

        usage.totalUsageInBytes -= allocationSize;
        usage.dataGraphUsageInBytes -= allocationSize;
    }

}  // namespace

static void PrintMessage(FfxInterface* backendInterface, uint32_t type, const char* message)
{
    ffxLogMessage(ffxLogComponentName(), static_cast<FfxMsgType>(type), message, backendInterface ? backendInterface->fpMessage : nullptr);
}

static void PrintBackendError(FfxInterface* backendInterface, const char* operation, VkResult result)
{
    char message[160] = {};
    snprintf(message, sizeof(message), "%s failed: VkResult %d", operation, static_cast<int>(result));
    ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, message, backendInterface ? backendInterface->fpMessage : nullptr);
}

static void PrintBackendError(FfxLogMessageCallback callback, const char* operation, VkResult result)
{
    char message[160] = {};
    snprintf(message, sizeof(message), "%s failed: VkResult %d", operation, static_cast<int>(result));
    ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, message, callback);
}

// prototypes for functions in the interface
FfxErrorCode     SetupMessageCallback(FfxInterface* backendInterface, FfxLogMessageCallback ffxMessageCallback);
FfxVersionNumber GetSDKVersionVK(FfxInterface* backendInterface);
FfxErrorCode     GetEffectGpuMemoryUsageVK(FfxInterface* backendInterface, FfxUInt32 effectContextId, FfxEffectMemoryUsage* outVramUsage);
FfxErrorCode     GetBackendGpuMemoryUsageVK(FfxInterface* backendInterface, FfxEffectMemoryUsage* outVramUsage);
FfxErrorCode     CreateBackendContextVK(FfxInterface* backendInterface, FfxEffect effect, FfxEffectBindlessConfig* bindlessConfig, FfxUInt32* effectContextId);
FfxErrorCode     GetDeviceCapabilitiesVK(FfxInterface* backendInterface, FfxDeviceCapabilities* deviceCapabilities);
FfxErrorCode     DestroyBackendContextVK(FfxInterface* backendInterface, FfxUInt32 effectContextId);
FfxErrorCode     CreateResourceVK(FfxInterface*                       backendInterface,
                                  const FfxCreateResourceDescription* desc,
                                  FfxUInt32                           effectContextId,
                                  FfxResourceInternal*                outTexture);
FfxErrorCode     DestroyResourceVK(FfxInterface* backendInterface, FfxResourceInternal resource, FfxUInt32 effectContextId);
FfxErrorCode     MapResourceVK(FfxInterface* backendInterface, FfxResourceInternal resource, void** ptr);
FfxErrorCode     UnmapResourceVK(FfxInterface* backendInterface, FfxResourceInternal resource);
FfxErrorCode     RegisterResourceVK(FfxInterface*        backendInterface,
                                    const FfxResource*   inResource,
                                    FfxUInt32            effectContextId,
                                    FfxResourceInternal* outResourceInternal);
FfxResource      GetResourceVK(FfxInterface* backendInterface, FfxResourceInternal resource);
FfxErrorCode     UnregisterResourcesVK(FfxInterface* backendInterface, FfxCommandList commandList, FfxUInt32 effectContextId);
FfxErrorCode     RegisterStaticResourceVK(FfxInterface* backendInterface, const FfxStaticResourceDescription* desc, FfxUInt32 effectContextId);
FfxResourceDescription GetResourceDescriptionVK(FfxInterface* backendInterface, FfxResourceInternal resource);
FfxErrorCode           StageConstantBufferDataVK(FfxInterface* backendInterface, void* data, FfxUInt32 size, FfxConstantBuffer* constantBuffer);
FfxErrorCode           CreateComputePipelineVK(FfxInterface*                 backendInterface,
                                               FfxEffect                     effect,
                                               FfxPass                       passId,
                                               uint32_t                      permutationOptions,
                                               const FfxPipelineDescription* desc,
                                               FfxUInt32                     effectContextId,
                                               FfxPipelineState*             outPass);
FfxErrorCode           CreateGraphicsPipelineVK(FfxInterface*                 backendInterface,
                                                FfxEffect                     effect,
                                                FfxPass                       passId,
                                                uint32_t                      permutationOptions,
                                                const FfxPipelineDescription* desc,
                                                FfxUInt32                     effectContextId,
                                                FfxPipelineState*             outPass);
FfxErrorCode           CreateDataGraphPipelineVK(FfxInterface*                 backendInterface,
                                                 FfxEffect                     effect,
                                                 FfxPass                       passId,
                                                 uint32_t                      permutationOptions,
                                                 const FfxPipelineDescription* desc,
                                                 FfxUInt32                     effectContextId,
                                                 FfxUInt32                     dataGraphWidth,
                                                 FfxUInt32                     dataGraphHeight,
                                                 FfxPipelineState*             outPass);
FfxErrorCode           CreateOpticalFlowPipelineVK(
              FfxInterface* backendInterface, const char* name, const FfxOpticalFlowDescription& ofDesc, FfxUInt32 effectContextId, FfxPipelineState* outPipeline);

FfxErrorCode DestroyPipelineVK(FfxInterface* backendInterface, FfxPipelineState* pipeline, FfxUInt32 effectContextId);
FfxErrorCode ScheduleGpuJobVK(FfxInterface* backendInterface, const FfxGpuJobDescription* job);
FfxErrorCode ExecuteGpuJobsVK(FfxInterface* backendInterface, FfxCommandList commandList, FfxUInt32 effectContextId);
void         RegisterConstantBufferAllocatorVK(FfxInterface* backendInterface, FfxConstantBufferAllocator fpConstantAllocator);

static VkDeviceContext sVkDeviceContext = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};

#define MAX_PIPELINE_USAGE_PER_FRAME (10)  // Required to make sure passes that are called more than once per-frame don't have their descriptors overwritten.

#define MAX_DESCRIPTOR_SET_LAYOUTS  (32)
#define MAX_DESCRIPTOR_SETS         (2)
#define MAX_RENDER_PASS_COUNT       (FFX_MAX_QUEUED_FRAMES)
#define MAX_IMAGE_VIEW_COUNT        (FFX_MAX_QUEUED_FRAMES * 4)
#define MAX_FRAME_BUFFER_COUNT      (FFX_MAX_QUEUED_FRAMES)
#define MAX_GRAPHICS_PIPELINE_COUNT (FFX_MAX_QUEUED_FRAMES)

#define FFX_MAX_BINDLESS_DESCRIPTOR_COUNT (65536)

// Offset the binding of samplers to avoid collisions
constexpr uint32_t SAMPLER_BINDING_SHIFT = 1000;

typedef struct ObjectBase_VK
{
    uint64_t  hash;
    FfxUInt32 visitedFlag;
} ObjectBase_VK;

typedef struct GraphicPipeline_VK : ObjectBase_VK
{
    VkPipeline handle;
} GraphicPipeline_VK;

typedef struct FrameBuffer_VK : ObjectBase_VK
{
    VkFramebuffer handle;
} FrameBuffer_VK;

typedef struct ImageView_VK : ObjectBase_VK
{
    VkImageView handle;
} ImageView_VK;

typedef struct RenderPass_VK : ObjectBase_VK
{
    VkRenderPass handle;
} RenderPass_VK;

typedef struct BackendContext_VK
{
    // store for resources and resourceViews
    typedef struct Resource
    {
#ifdef _DEBUG
        char resourceName[64] = {};
#endif
        union
        {
            struct
            {
                VkImage  imageResource;
                VkBuffer aliasedBufferResource;
            };
            VkBuffer bufferResource;
            struct
            {
                VkTensorARM tensorResource;
                VkImage     aliasedTensorImageResource;   // for tensor-image aliasing
                VkBuffer    aliasedTensorBufferResource;  // for tensor-buffer aliasing
            };
        };

        FfxResourceDescription resourceDescription;
        FfxResourceStates      initialState;
        FfxResourceStates      currentState;
        int32_t                srvViewIndex;
        int32_t                uavViewIndex;
        uint32_t               uavViewCount;
        int32_t                tensorViewIndex;

        VkDeviceMemory        deviceMemory;
        VkDeviceSize          allocationSize;
        VkMemoryPropertyFlags memoryProperties;

        // Static resource that owns this image's one-shot undefined state, or 0.
        uint32_t undefinedStateOwnerIndex;
        bool     undefined;
        bool     dynamic;
        uint64_t registrationId;

    } Resource;

    typedef struct PipelineLayout
    {
        VkSampler             samplers[FFX_MAX_SAMPLERS];
        VkDescriptorSetLayout descriptorSetLayout;
        VkDescriptorSet       descriptorSets[FFX_MAX_QUEUED_FRAMES * MAX_PIPELINE_USAGE_PER_FRAME];
        uint32_t              descriptorSetIndex;
        VkPipelineLayout      pipelineLayout;
        int32_t               staticTextureSrvSet;
        int32_t               staticBufferSrvSet;
        int32_t               staticTextureUavSet;
        int32_t               staticBufferUavSet;

        // Only used by graphics pipeline
        VkShaderModule fragShaderModule;
        VkShaderModule vertShaderModule;
        FfxEffect      specializationEffect;
        uint32_t       specializationOptions;

        RenderPass_VK renderPass[MAX_RENDER_PASS_COUNT];
        FfxUInt32     renderPassIndex;

        ImageView_VK imageView[MAX_IMAGE_VIEW_COUNT];
        FfxUInt32    imageViewIndex;

        FrameBuffer_VK frameBuffer[MAX_FRAME_BUFFER_COUNT];
        FfxUInt32      frameBufferIndex;

        GraphicPipeline_VK graphicsPipeline[MAX_GRAPHICS_PIPELINE_COUNT];
        FfxUInt32          graphicsPipelineIndex;

        // Data graph pipeline session memory owned by this pipeline layout.
        VkDeviceMemory dataGraphSessionMemory;
        VkDeviceSize   dataGraphSessionMemorySize;

        char      name[64];
        FfxUInt32 effectContextId;
    } PipelineLayout;

    uint32_t refCount;
    uint32_t maxEffectContexts;
    uint64_t nextResourceRegistrationId;

    FfxGpuVendorId     gpuVendorId                 = FfxGpuVendorId::NotQueried;
    VkInstance         instance                    = VK_NULL_HANDLE;
    VkDevice           device                      = VK_NULL_HANDLE;
    VkPhysicalDevice   physicalDevice              = VK_NULL_HANDLE;
    VkFormatProperties packed10FormatProperties[2] = {};

    FfxGpuJobDescription* pGpuJobs;
    uint32_t              gpuJobCount = 0;

    typedef struct VkResourceView
    {
        VkImageView     imageView;
        VkTensorViewARM tensorView;
    } VkResourceView;
    VkResourceView* pResourceViews;

    uint8_t* pStagingRingBuffer;
    uint32_t stagingRingBufferBase = 0;

    PipelineLayout* pPipelineLayouts;

    VkDescriptorPool descriptorPool;
    uint32_t         bindlessBase;

    VkImageMemoryBarrier2    imageMemoryBarriers[FFX_MAX_BARRIERS]  = {};
    VkBufferMemoryBarrier2   bufferMemoryBarriers[FFX_MAX_BARRIERS] = {};
    VkTensorMemoryBarrierARM tensorMemoryBarriers[FFX_MAX_BARRIERS] = {};
    uint32_t                 scheduledImageBarrierCount             = 0;
    uint32_t                 scheduledBufferBarrierCount            = 0;
    uint32_t                 scheduledTensorBarrierCount            = 0;

    typedef struct alignas(32) EffectContext
    {
        // Effect identifier -- used for various resource callbacks to application
        FfxEffect effectId;

        // Resource allocation
        uint32_t nextStaticResource;
        uint32_t nextDynamicResource;

        // UAV offsets
        uint32_t nextStaticResourceView;
        uint32_t nextDynamicResourceView[FFX_MAX_QUEUED_FRAMES];

        // Bindless descriptors
        uint32_t              bindlessTextureSrvHeapStart;
        uint32_t              bindlessTextureSrvHeapSize;
        uint32_t              bindlessBufferSrvHeapSize;
        uint32_t              bindlessTextureUavHeapStart;
        uint32_t              bindlessTextureUavHeapSize;
        uint32_t              bindlessBufferUavHeapSize;
        VkDescriptorPool      bindlessDescriptorPool;
        VkDescriptorSetLayout bindlessTextureSrvDescriptorSetLayout;
        VkDescriptorSetLayout bindlessBufferSrvDescriptorSetLayout;
        VkDescriptorSetLayout bindlessTextureUavDescriptorSetLayout;
        VkDescriptorSetLayout bindlessBufferUavDescriptorSetLayout;
        VkDescriptorSet       bindlessTextureSrvDescriptorSet;
        VkDescriptorSet       bindlessBufferSrvDescriptorSet;
        VkDescriptorSet       bindlessTextureUavDescriptorSet;
        VkDescriptorSet       bindlessBufferUavDescriptorSet;

        // Pipeline layout
        uint32_t nextPipelineLayout;

        // the frame index for the context
        uint32_t frameIndex;

        // Usage
        bool active;

        // VRAM usage
        FfxEffectMemoryUsage vramUsage;

    } EffectContext;

    Resource*      pResources;
    EffectContext* pEffectContexts;

    // Allocation defaults
    static constexpr uint64_t  kUniformBufferMutexInitMagic = 0x464658564B4D5458ULL;
    FfxConstantAllocation      FallbackConstantAllocator(void* data, FfxUInt64 dataSize, FfxErrorCode* outError = nullptr);
    FfxConstantBufferAllocator fpConstantAllocator              = nullptr;
    VkDeviceMemory             uniformBufferMemory              = VK_NULL_HANDLE;
    VkMemoryPropertyFlags      uniformBufferMemoryProperties    = 0;
    VkDeviceSize               minUniformBufferOffsetAlignment  = 1;
    VkDeviceSize               uniformBufferAlignment           = 0;
    VkDeviceSize               uniformBufferNonCoherentAtomSize = 1;
    VkDeviceSize               uniformBufferMaxRange            = 0;
    void*                      uniformBufferMem                 = nullptr;
    VkBuffer                   uniformBuffer                    = VK_NULL_HANDLE;
    VkDeviceSize               uniformBufferSize                = 0;
    VkDeviceSize               uniformBufferAllocationSize      = 0;
    VkDeviceSize               uniformBufferOffset              = 0;
    uint64_t                   uniformBufferMutexInitMagic      = 0;
    std::mutex                 uniformBufferMutex;

    uint32_t               numDeviceExtensions = 0;
    VkExtensionProperties* extensionProperties = nullptr;

} BackendContext_VK;

// Check cached packed-format support before creating images or fragment pipelines.
static FfxErrorCode validatePacked10FormatUsageVK(
    const BackendContext_VK* backendContext, FfxSurfaceFormat format, FfxResourceUsage usage, VkImageTiling tiling, bool linearFiltering = false)
{
    uint32_t formatIndex = 0;
    if (format == FFX_SURFACE_FORMAT_R10G10B10A2_UNORM)
        formatIndex = 1;
    else if (format != FFX_SURFACE_FORMAT_B10G10R10A2_UNORM)
        return FFX_OK;

    const VkFormatProperties&  properties = backendContext->packed10FormatProperties[formatIndex];
    const VkFormatFeatureFlags available  = tiling == VK_IMAGE_TILING_LINEAR ? properties.linearTilingFeatures : properties.optimalTilingFeatures;
    VkFormatFeatureFlags       required   = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if (usage & FFX_RESOURCE_USAGE_RENDERTARGET)
        required |= VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
    if (linearFiltering)
        required |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((available & required) != required)
        return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "packed 10-bit format lacks the required sampling, filtering or color-attachment support");
    return FFX_OK;
}

FFX_API size_t ffxGetScratchMemorySizeVK(VkDeviceContext& deviceContext, size_t maxContexts)
{
    uint32_t numExtensions = 0;

    if (deviceContext.vkInstance)
    {
        VulkanWrapper().vkEnumerateDeviceExtensionProperties(deviceContext.vkPhysicalDevice, nullptr, &numExtensions, nullptr);
    }

    uint32_t extensionPropArraySize = sizeof(VkExtensionProperties) * numExtensions;
    uint32_t gpuJobDescArraySize    = FFX_ALIGN_UP(maxContexts * FFX_MAX_GPU_JOBS * sizeof(FfxGpuJobDescription), sizeof(uint32_t));
    uint32_t resourceViewArraySize  = FFX_ALIGN_UP(
        ((maxContexts * FFX_MAX_QUEUED_FRAMES * FFX_MAX_RESOURCE_COUNT * 2) + FFX_MAX_BINDLESS_DESCRIPTOR_COUNT) * sizeof(BackendContext_VK::VkResourceView),
        sizeof(uint32_t));
    uint32_t stagingRingBufferArraySize = FFX_ALIGN_UP(maxContexts * FFX_CONSTANT_BUFFER_RING_BUFFER_SIZE, sizeof(uint32_t));
    uint32_t pipelineArraySize          = FFX_ALIGN_UP(maxContexts * FFX_MAX_PASS_COUNT * sizeof(BackendContext_VK::PipelineLayout), sizeof(uint32_t));
    uint32_t resourceArraySize          = FFX_ALIGN_UP(maxContexts * FFX_MAX_RESOURCE_COUNT * sizeof(BackendContext_VK::Resource), sizeof(uint32_t));
    uint32_t contextArraySize           = FFX_ALIGN_UP(maxContexts * sizeof(BackendContext_VK::EffectContext), sizeof(uint32_t));
    // Extra padding to allow aligning pEffectContexts to its required alignment
    uint32_t effectContextAlignPadding = alignof(BackendContext_VK::EffectContext) - 1;

    return FFX_ALIGN_UP(sizeof(BackendContext_VK) + extensionPropArraySize + gpuJobDescArraySize + resourceViewArraySize + stagingRingBufferArraySize +
                            pipelineArraySize + resourceArraySize + effectContextAlignPadding + contextArraySize,
                        sizeof(uint64_t));
}

// Clears a BackendContext_VK scratch buffer while safely managing uniformBufferMutex lifetime
// across initial creation, context reset, and scratch-buffer reuse.
static void reinitializeBackendContextMemoryVK(BackendContext_VK* backendContext)
{
    if (backendContext->uniformBufferMutexInitMagic == BackendContext_VK::kUniformBufferMutexInitMagic)
    {
        backendContext->uniformBufferMutex.~mutex();
    }
    memset(backendContext, 0, sizeof(*backendContext));
    new (&backendContext->uniformBufferMutex) std::mutex();
    backendContext->uniformBufferMutexInitMagic = BackendContext_VK::kUniformBufferMutexInitMagic;
}

// Create a FfxDevice from a VkDevice
FfxDevice ffxGetDeviceVK(VkDeviceContext* vkDeviceContext)
{
    sVkDeviceContext = *vkDeviceContext;
    return reinterpret_cast<FfxDevice>(&sVkDeviceContext);
}

FfxErrorCode ffxGetInterfaceVK(FfxInterface* backendInterface, FfxDevice device, void* scratchBuffer, size_t scratchBufferSize, size_t maxContexts)
{
    FFX_RETURN_ON_ERROR(backendInterface, FFX_ERROR_INVALID_POINTER);
    FFX_RETURN_ON_ERROR(scratchBuffer, FFX_ERROR_INVALID_POINTER);
    FFX_RETURN_ON_ERROR(scratchBufferSize >= ffxGetScratchMemorySizeVK(*(VkDeviceContext*)device, maxContexts), FFX_ERROR_INSUFFICIENT_MEMORY);

    // The backend print message callback should set by user by calling fpSetMessageCallback.
    backendInterface->fpMessage                     = nullptr;
    backendInterface->fpSetMessageCallback          = SetupMessageCallback;
    backendInterface->fpGetSDKVersion               = GetSDKVersionVK;
    backendInterface->fpGetEffectGpuMemoryUsage     = GetEffectGpuMemoryUsageVK;
    backendInterface->fpGetBackendGpuMemoryUsage    = GetBackendGpuMemoryUsageVK;
    backendInterface->fpCreateBackendContext        = CreateBackendContextVK;
    backendInterface->fpGetDeviceCapabilities       = GetDeviceCapabilitiesVK;
    backendInterface->fpDestroyBackendContext       = DestroyBackendContextVK;
    backendInterface->fpCreateResource              = CreateResourceVK;
    backendInterface->fpDestroyResource             = DestroyResourceVK;
    backendInterface->fpMapResource                 = MapResourceVK;
    backendInterface->fpUnmapResource               = UnmapResourceVK;
    backendInterface->fpRegisterResource            = RegisterResourceVK;
    backendInterface->fpGetResource                 = GetResourceVK;
    backendInterface->fpUnregisterResources         = UnregisterResourcesVK;
    backendInterface->fpRegisterStaticResource      = RegisterStaticResourceVK;
    backendInterface->fpGetResourceDescription      = GetResourceDescriptionVK;
    backendInterface->fpStageConstantBufferDataFunc = StageConstantBufferDataVK;
    backendInterface->fpCreateComputePipeline       = CreateComputePipelineVK;

    // ARM
    backendInterface->fpCreateGraphicsPipeline    = CreateGraphicsPipelineVK;
    backendInterface->fpCreateDataGraphPipeline   = CreateDataGraphPipelineVK;
    backendInterface->fpCreateOpticalFlowPipeline = CreateOpticalFlowPipelineVK;
    // ~ARM
    backendInterface->fpDestroyPipeline                 = DestroyPipelineVK;
    backendInterface->fpGetPermutationBlobByIndex       = ffxGetPermutationBlobByIndex;
    backendInterface->fpScheduleGpuJob                  = ScheduleGpuJobVK;
    backendInterface->fpExecuteGpuJobs                  = ExecuteGpuJobsVK;
    backendInterface->fpRegisterConstantBufferAllocator = RegisterConstantBufferAllocatorVK;
#if defined(FFX_FI)
    backendInterface->fpSwapChainConfigureFrameGeneration = ffxSetFrameGenerationConfigToSwapchainVK;
#else
    backendInterface->fpSwapChainConfigureFrameGeneration = nullptr;
#endif

    // Memory assignments
    backendInterface->scratchBuffer     = scratchBuffer;
    backendInterface->scratchBufferSize = scratchBufferSize;

    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    FFX_RETURN_ON_ERROR(!backendContext->refCount, FFX_ERROR_BACKEND_API_ERROR);

    // Clear everything out while ending any prior uniformBufferMutex lifetime on reused scratch buffers.
    reinitializeBackendContextMemoryVK(backendContext);

    // Map the device
    backendInterface->device = device;

    // Assign the max number of contexts we'll be using
    backendContext->maxEffectContexts = (uint32_t)maxContexts;

    // Mark the device capabilities as uninitialized
    backendInterface->devCapInitialized = false;

    return FFX_OK;
}

FfxCommandList ffxGetCommandListVK(VkCommandBuffer cmdBuf)
{
    FFX_ASSERT(NULL != cmdBuf);
    return reinterpret_cast<FfxCommandList>(cmdBuf);
}

FfxPipeline ffxGetPipelineVK(VkPipeline pipeline)
{
    FFX_ASSERT(NULL != pipeline);
    return reinterpret_cast<FfxPipeline>(pipeline);
}

FfxResource ffxGetResourceVK(void*                  vkResource,
                             FfxResourceDescription ffxResDescription,
                             const char*            ffxResName,
                             FfxResourceStates      state /*=FFX_RESOURCE_STATE_COMPUTE_READ*/)
{
    FfxResource resource = {};
    resource.resource    = vkResource;
    resource.state       = state;
    resource.description = ffxResDescription;

#ifdef _DEBUG
    if (ffxResName)
    {
        ffxCopyBoundedString(resource.name, ffxResName);
    }
#endif

    return resource;
}

uint32_t findMemoryTypeIndex(BackendContext_VK*     backendContext,
                             VkMemoryRequirements   memRequirements,
                             VkMemoryPropertyFlags  requestedProperties,
                             VkMemoryPropertyFlags& outProperties)
{
    FFX_ASSERT(NULL != backendContext);
    FFX_ASSERT(NULL != backendContext->physicalDevice);

    VkPhysicalDeviceMemoryProperties memProperties;
    VulkanWrapper().vkGetPhysicalDeviceMemoryProperties(backendContext->physicalDevice, &memProperties);

    uint32_t bestCandidate = UINT32_MAX;

    // If just device-local memory is requested, make sure this is the invisible heap to prevent over-subscribing the local heap
    if (requestedProperties == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
    {
        for (uint32_t i = 0; i < memProperties.memoryTypeCount; i++)
        {
            const auto propertyFlags    = memProperties.memoryTypes[i].propertyFlags;
            const bool onlyDeviceMemory = (propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && !(propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
            if ((memRequirements.memoryTypeBits & (1 << i)) && onlyDeviceMemory)
            {
                bestCandidate = i;
                outProperties = propertyFlags;
                break;
            }
        }
    }

    // If there is no candidate found yet, let's use whatever that suites our needs.
    if (UINT32_MAX == bestCandidate)
    {
        const bool requestHostVisible = requestedProperties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        for (uint32_t i = 0; i < memProperties.memoryTypeCount; i++)
        {
            const auto propertyFlags = memProperties.memoryTypes[i].propertyFlags;
            if ((memRequirements.memoryTypeBits & (1 << i)) && (propertyFlags & requestedProperties) == requestedProperties)
            {
                bestCandidate = i;
                outProperties = propertyFlags;

                // If host-visible memory is requested, we keep iterating unless host coherent is found.
                // Otherwise, we just choose the first one that suites our needs.
                if (!requestHostVisible || (propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
                {
                    break;
                }
            }
        }
    }

    return bestCandidate;
}

VkBufferUsageFlags ffxGetVKBufferUsageFlagsFromResourceUsage(FfxResourceUsage flags)
{
    VkBufferUsageFlags indirectBit = 0;

    if (FFX_CONTAINS_FLAG(flags, FFX_RESOURCE_USAGE_INDIRECT))
        indirectBit = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;

    if (FFX_CONTAINS_FLAG(flags, FFX_RESOURCE_USAGE_UAV))
        return indirectBit | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    else
        return indirectBit | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
}

VkImageType ffxGetVKImageTypeFromResourceType(FfxResourceType type)
{
    switch (type)
    {
    case (FFX_RESOURCE_TYPE_TEXTURE1D):
        return VK_IMAGE_TYPE_1D;
    case (FFX_RESOURCE_TYPE_TEXTURE2D):
    case (FFX_RESOURCE_TYPE_TEXTURE_CUBE):
        return VK_IMAGE_TYPE_2D;
    case (FFX_RESOURCE_TYPE_TEXTURE3D):
        return VK_IMAGE_TYPE_3D;
    default:
        return VK_IMAGE_TYPE_MAX_ENUM;
    }
}

#define FFX_MAX_IMAGE_COPY_MIPS 14  // Will handle 4k down to 1x1

namespace
{
    constexpr uint32_t kDepthStencilBufferCopyOffsetAlignment = 4;

    struct FfxBufferImageCopyRegionVK
    {
        VkExtent3D extent;
        uint32_t   layerCount;
    };

    struct FfxImageCopyRegionVK
    {
        VkExtent3D extent;
        uint32_t   srcLayerCount;
        uint32_t   dstLayerCount;
    };

    VkImageViewType ffxGetVKImageViewTypeFromResourceDescription(const FfxResourceDescription& description, bool requestArrayView)
    {
        switch (description.type)
        {
        case FFX_RESOURCE_TYPE_TEXTURE1D:
            return (description.depth > 1 || requestArrayView) ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
        case FFX_RESOURCE_TYPE_TEXTURE2D:
            return (description.depth > 1 || requestArrayView) ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        case FFX_RESOURCE_TYPE_TEXTURE_CUBE:
            return requestArrayView ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
        case FFX_RESOURCE_TYPE_TEXTURE3D:
            return VK_IMAGE_VIEW_TYPE_3D;
        default:
            return VK_IMAGE_VIEW_TYPE_MAX_ENUM;
        }
    }

    bool ffxCanCreateStorageImageViewVK(const FfxResourceDescription& description)
    {
        return description.type != FFX_RESOURCE_TYPE_TEXTURE_CUBE;
    }

    bool ffxIsCubeLayerCountValidVK(const FfxResourceDescription& description)
    {
        return description.type != FFX_RESOURCE_TYPE_TEXTURE_CUBE ||
               (description.width > 0 && description.width == description.height && description.depth == 6);
    }

    uint32_t ffxGetFullMipCountVK(const FfxResourceDescription& description)
    {
        uint32_t maxDimension = description.width;
        if (description.type == FFX_RESOURCE_TYPE_TEXTURE2D || description.type == FFX_RESOURCE_TYPE_TEXTURE_CUBE ||
            description.type == FFX_RESOURCE_TYPE_TEXTURE3D)
        {
            maxDimension = description.height > maxDimension ? description.height : maxDimension;
        }
        if (description.type == FFX_RESOURCE_TYPE_TEXTURE3D)
            maxDimension = description.depth > maxDimension ? description.depth : maxDimension;

        uint32_t mipCount = 0;
        while (maxDimension > 0)
        {
            ++mipCount;
            maxDimension >>= 1;
        }
        return mipCount;
    }

    bool ffxIsMipCountValidVK(const FfxResourceDescription& description)
    {
        switch (description.type)
        {
        case FFX_RESOURCE_TYPE_TEXTURE1D:
        case FFX_RESOURCE_TYPE_TEXTURE2D:
        case FFX_RESOURCE_TYPE_TEXTURE_CUBE:
        case FFX_RESOURCE_TYPE_TEXTURE3D:
        {
            const uint32_t fullMipCount = ffxGetFullMipCountVK(description);
            return fullMipCount > 0 && (description.mipCount == 0 || description.mipCount <= fullMipCount);
        }
        default:
            return true;
        }
    }

    uint32_t ffxGetEffectiveMipCountVK(const FfxResourceDescription& description)
    {
        return description.mipCount > 0 ? description.mipCount : ffxGetFullMipCountVK(description);
    }

    bool ffxGetSurfaceFormatSizeVK(FfxSurfaceFormat format, uint32_t& size)
    {
        size = ffx::internal::getSurfaceFormatBytesPerPixel(format);
        return size != 0;
    }

    FfxErrorCode ffxGetBufferImageCopyRegionVK(const FfxResourceDescription& src,
                                               const FfxResourceDescription& dst,
                                               uint32_t                      srcOffset,
                                               FfxBufferImageCopyRegionVK&   region)
    {
        if (src.type != FFX_RESOURCE_TYPE_BUFFER || !ffxIsCubeLayerCountValidVK(dst))
            return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "invalid source buffer or destination cube description for buffer-to-image copy");

        switch (dst.type)
        {
        case FFX_RESOURCE_TYPE_TEXTURE1D:
            if (dst.width == 0 || dst.depth == 0)
                return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "destination 1D image dimensions must be nonzero");
            region = {{dst.width, 1, 1}, dst.depth};
            break;
        case FFX_RESOURCE_TYPE_TEXTURE2D:
        case FFX_RESOURCE_TYPE_TEXTURE_CUBE:
            if (dst.width == 0 || dst.height == 0 || dst.depth == 0)
                return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "destination 2D or cube image dimensions must be nonzero");
            region = {{dst.width, dst.height, 1}, dst.depth};
            break;
        case FFX_RESOURCE_TYPE_TEXTURE3D:
            if (dst.width == 0 || dst.height == 0 || dst.depth == 0)
                return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "destination 3D image dimensions must be nonzero");
            region = {{dst.width, dst.height, dst.depth}, 1};
            break;
        default:
            return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "unsupported destination resource type for buffer-to-image copy");
        }

        uint64_t   requiredSize = 1;
        const auto multiply     = [&requiredSize](uint32_t factor) {
            if (factor == 0 || requiredSize > (std::numeric_limits<uint64_t>::max)() / factor)
                return false;
            requiredSize *= factor;
            return true;
        };
        uint32_t surfaceFormatSize = 0;
        if (!ffxGetSurfaceFormatSizeVK(dst.format, surfaceFormatSize) || !multiply(surfaceFormatSize) || !multiply(region.extent.width) ||
            !multiply(region.extent.height) || !multiply(region.extent.depth) || !multiply(region.layerCount))
        {
            return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "invalid destination format or byte size overflow in buffer-to-image copy");
        }

        const bool isDepthOrStencil =
            FFX_CONTAINS_FLAG(dst.usage, FFX_RESOURCE_USAGE_DEPTHTARGET) || FFX_CONTAINS_FLAG(dst.usage, FFX_RESOURCE_USAGE_STENCILTARGET);
        const uint32_t bufferImageCopyOffsetAlignment =
            isDepthOrStencil ? (surfaceFormatSize > kDepthStencilBufferCopyOffsetAlignment ? surfaceFormatSize : kDepthStencilBufferCopyOffsetAlignment)
                             : surfaceFormatSize;
        const uint64_t copyOffset = srcOffset;
        if (bufferImageCopyOffsetAlignment == 0 || srcOffset % bufferImageCopyOffsetAlignment != 0 ||
            requiredSize > (std::numeric_limits<uint64_t>::max)() - copyOffset)
            return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "unaligned or overflowing source buffer offset in buffer-to-image copy");

        if (copyOffset + requiredSize > src.width)
            return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "source buffer is too small for buffer-to-image copy");

        return FFX_OK;
    }

    FfxErrorCode ffxGetImageCopyRegionVK(
        const FfxResourceDescription& src, const FfxResourceDescription& dst, uint32_t mip, FfxCopyJobMode mode, FfxImageCopyRegionVK& region)
    {
        if (mip >= FFX_MAX_IMAGE_COPY_MIPS)
            return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "image copy mip level exceeds FFX_MAX_IMAGE_COPY_MIPS");

        if (!ffxIsMipCountValidVK(src) || !ffxIsMipCountValidVK(dst) || ffxGetEffectiveMipCountVK(src) <= mip || ffxGetEffectiveMipCountVK(dst) <= mip ||
            mip >= ffxGetFullMipCountVK(src) || mip >= ffxGetFullMipCountVK(dst))
        {
            return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "invalid mip level or resource mip count for image copy");
        }

        const VkImageType srcImageType = ffxGetVKImageTypeFromResourceType(src.type);
        const VkImageType dstImageType = ffxGetVKImageTypeFromResourceType(dst.type);
        const bool        is2D3DCopy =
            (srcImageType == VK_IMAGE_TYPE_2D && dstImageType == VK_IMAGE_TYPE_3D) || (srcImageType == VK_IMAGE_TYPE_3D && dstImageType == VK_IMAGE_TYPE_2D);
        if (srcImageType == VK_IMAGE_TYPE_MAX_ENUM || dstImageType == VK_IMAGE_TYPE_MAX_ENUM || (srcImageType != dstImageType && !is2D3DCopy) ||
            !ffxIsCubeLayerCountValidVK(src) || !ffxIsCubeLayerCountValidVK(dst))
        {
            return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "incompatible or invalid image resource descriptions for image copy");
        }
        if (src.width == 0 || dst.width == 0 || (srcImageType != VK_IMAGE_TYPE_1D && (src.height == 0 || dst.height == 0)) || src.depth == 0 || dst.depth == 0)
        {
            return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "image copy source and destination dimensions must be nonzero");
        }

        const auto mipDimension = [mip](uint32_t dimension) {
            const uint32_t shifted = dimension >> mip;
            return shifted > 0 ? shifted : 1u;
        };

        if (is2D3DCopy)
        {
            const auto sliceExtent = [&](const FfxResourceDescription& description, VkImageType imageType) {
                return VkExtent3D{
                    mipDimension(description.width),
                    mipDimension(description.height),
                    imageType == VK_IMAGE_TYPE_3D ? mipDimension(description.depth) : description.depth,
                };
            };
            const VkExtent3D srcExtent = sliceExtent(src, srcImageType);
            const VkExtent3D dstExtent = sliceExtent(dst, dstImageType);
            const auto       fits      = [](const VkExtent3D& selected, const VkExtent3D& available) {
                return selected.width <= available.width && selected.height <= available.height && selected.depth <= available.depth;
            };

            switch (mode)
            {
            case FFX_GPU_COPY_SRC_EXTENT:
                if (!fits(srcExtent, dstExtent))
                    return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "source copy extent exceeds destination subresource bounds");
                region.extent = srcExtent;
                break;
            case FFX_GPU_COPY_DST_EXTENT:
                if (!fits(dstExtent, srcExtent))
                    return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "destination copy extent exceeds source subresource bounds");
                region.extent = dstExtent;
                break;
            case FFX_GPU_COPY_MIN_EXTENT:
                region.extent = {srcExtent.width < dstExtent.width ? srcExtent.width : dstExtent.width,
                                 srcExtent.height < dstExtent.height ? srcExtent.height : dstExtent.height,
                                 srcExtent.depth < dstExtent.depth ? srcExtent.depth : dstExtent.depth};
                break;
            default:
                return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "unsupported copy mode in Vulkan backend");
            }

            region.srcLayerCount = srcImageType == VK_IMAGE_TYPE_3D ? 1u : region.extent.depth;
            region.dstLayerCount = dstImageType == VK_IMAGE_TYPE_3D ? 1u : region.extent.depth;
            return (region.srcLayerCount > 0 && region.dstLayerCount > 0) ? FFX_OK
                                                                          : ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "image copy layer count must be nonzero");
        }

        const bool is3D      = srcImageType == VK_IMAGE_TYPE_3D;
        const auto mipExtent = [&](const FfxResourceDescription& description, VkImageType imageType) {
            return VkExtent3D{mipDimension(description.width),
                              imageType == VK_IMAGE_TYPE_1D ? 1u : mipDimension(description.height),
                              imageType == VK_IMAGE_TYPE_3D ? mipDimension(description.depth) : 1u};
        };
        const VkExtent3D srcExtent = mipExtent(src, srcImageType);
        const VkExtent3D dstExtent = mipExtent(dst, dstImageType);
        const uint32_t   srcLayers = is3D ? 1u : src.depth;
        const uint32_t   dstLayers = is3D ? 1u : dst.depth;
        const auto       fits      = [](const VkExtent3D& selected, uint32_t selectedLayers, const VkExtent3D& available, uint32_t availableLayers) {
            return selected.width <= available.width && selected.height <= available.height && selected.depth <= available.depth &&
                   selectedLayers <= availableLayers;
        };

        switch (mode)
        {
        case FFX_GPU_COPY_SRC_EXTENT:
            if (!fits(srcExtent, srcLayers, dstExtent, dstLayers))
                return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "source copy extent exceeds destination subresource bounds");
            region = {srcExtent, srcLayers, srcLayers};
            break;
        case FFX_GPU_COPY_DST_EXTENT:
            if (!fits(dstExtent, dstLayers, srcExtent, srcLayers))
                return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "destination copy extent exceeds source subresource bounds");
            region = {dstExtent, dstLayers, dstLayers};
            break;
        case FFX_GPU_COPY_MIN_EXTENT:
        {
            const uint32_t minLayers = srcLayers < dstLayers ? srcLayers : dstLayers;
            region.extent            = {srcExtent.width < dstExtent.width ? srcExtent.width : dstExtent.width,
                             srcExtent.height < dstExtent.height ? srcExtent.height : dstExtent.height,
                             srcExtent.depth < dstExtent.depth ? srcExtent.depth : dstExtent.depth};
            region.srcLayerCount     = minLayers;
            region.dstLayerCount     = minLayers;
            break;
        }
        default:
            return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "unsupported copy mode in Vulkan backend");
        }

        return (region.srcLayerCount > 0 && region.dstLayerCount > 0) ? FFX_OK
                                                                      : ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "image copy layer count must be nonzero");
    }
}  // namespace

bool ffxIsSurfaceFormatSRGB(FfxSurfaceFormat fmt)
{
    switch (fmt)
    {
    case (FFX_SURFACE_FORMAT_R8G8B8A8_SRGB):
    case (FFX_SURFACE_FORMAT_B8G8R8A8_SRGB):
        return true;
    case (FFX_SURFACE_FORMAT_R32G32B32A32_TYPELESS):
    case (FFX_SURFACE_FORMAT_R32G32B32A32_UINT):
    case (FFX_SURFACE_FORMAT_R32G32B32A32_FLOAT):
    case (FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT):
    case (FFX_SURFACE_FORMAT_R32G32B32_FLOAT):
    case (FFX_SURFACE_FORMAT_R32G32_FLOAT):
    case (FFX_SURFACE_FORMAT_R8_UINT):
    case (FFX_SURFACE_FORMAT_R32_UINT):
    case (FFX_SURFACE_FORMAT_R8G8B8A8_TYPELESS):
    case (FFX_SURFACE_FORMAT_R8G8B8A8_UNORM):
    case (FFX_SURFACE_FORMAT_R8G8B8A8_SNORM):
    case (FFX_SURFACE_FORMAT_B8G8R8A8_TYPELESS):
    case (FFX_SURFACE_FORMAT_B8G8R8A8_UNORM):
    case (FFX_SURFACE_FORMAT_R11G11B10_FLOAT):
    case (FFX_SURFACE_FORMAT_R10G10B10A2_UNORM):
    case (FFX_SURFACE_FORMAT_B10G10R10A2_UNORM):
    case (FFX_SURFACE_FORMAT_R16G16_FLOAT):
    case (FFX_SURFACE_FORMAT_R16G16_UINT):
    case (FFX_SURFACE_FORMAT_R16G16_SINT):
    case (FFX_SURFACE_FORMAT_R16_FLOAT):
    case (FFX_SURFACE_FORMAT_R16_UINT):
    case (FFX_SURFACE_FORMAT_R16_UNORM):
    case (FFX_SURFACE_FORMAT_R16_SNORM):
    case (FFX_SURFACE_FORMAT_R8_UNORM):
    case (FFX_SURFACE_FORMAT_R8_SNORM):
    case (FFX_SURFACE_FORMAT_R8_SINT):
    case (FFX_SURFACE_FORMAT_R8G8_UNORM):
    case (FFX_SURFACE_FORMAT_R8G8_UINT):
    case (FFX_SURFACE_FORMAT_R8G8_SINT):
    case (FFX_SURFACE_FORMAT_R32_FLOAT):
    case (FFX_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP):
    case (FFX_SURFACE_FORMAT_UNKNOWN):
        return false;
    default:
        FFX_ASSERT_MESSAGE(false, "Format not yet supported");
        return false;
    }
}

FfxSurfaceFormat ffxGetSurfaceFormatFromGamma(FfxSurfaceFormat fmt)
{
    switch (fmt)
    {
    case (FFX_SURFACE_FORMAT_R8G8B8A8_SRGB):
        return FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
    case (FFX_SURFACE_FORMAT_B8G8R8A8_SRGB):
        return FFX_SURFACE_FORMAT_B8G8R8A8_UNORM;
    default:
        return fmt;
    }
}

FfxSurfaceFormat ffxGetSurfaceFormatToGamma(FfxSurfaceFormat fmt)
{
    switch (fmt)
    {
    case (FFX_SURFACE_FORMAT_R8G8B8A8_UNORM):
        return FFX_SURFACE_FORMAT_R8G8B8A8_SRGB;
    case (FFX_SURFACE_FORMAT_B8G8R8A8_UNORM):
        return FFX_SURFACE_FORMAT_B8G8R8A8_SRGB;
    default:
        return fmt;
    }
}

uint8_t ffxGetBytesPerElementFromSurfaceFormat(FfxSurfaceFormat fmt)
{
    uint32_t size = 0;
    return ffxGetSurfaceFormatSizeVK(fmt, size) ? static_cast<uint8_t>(size) : 1;
}

VkFormat ffxGetVkFormatFromSurfaceFormat(FfxSurfaceFormat fmt)
{
    switch (fmt)
    {
    case (FFX_SURFACE_FORMAT_UNKNOWN):
        return VK_FORMAT_UNDEFINED;
    case (FFX_SURFACE_FORMAT_R32G32B32A32_TYPELESS):
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    case (FFX_SURFACE_FORMAT_R32G32B32A32_UINT):
        return VK_FORMAT_R32G32B32A32_UINT;
    case (FFX_SURFACE_FORMAT_R32G32B32A32_FLOAT):
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    case (FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT):
        return VK_FORMAT_R16G16B16A16_SFLOAT;
    case (FFX_SURFACE_FORMAT_R32G32B32_FLOAT):
        return VK_FORMAT_R32G32B32_SFLOAT;
    case (FFX_SURFACE_FORMAT_R32G32_FLOAT):
        return VK_FORMAT_R32G32_SFLOAT;
    case (FFX_SURFACE_FORMAT_R8_UINT):
        return VK_FORMAT_R8_UINT;
    case (FFX_SURFACE_FORMAT_R8_SINT):
        return VK_FORMAT_R8_SINT;
    case (FFX_SURFACE_FORMAT_R32_UINT):
        return VK_FORMAT_R32_UINT;
    case (FFX_SURFACE_FORMAT_R8G8B8A8_TYPELESS):
        return VK_FORMAT_R8G8B8A8_UNORM;
    case (FFX_SURFACE_FORMAT_R8G8B8A8_UNORM):
        return VK_FORMAT_R8G8B8A8_UNORM;
    case (FFX_SURFACE_FORMAT_R8G8B8A8_SNORM):
        return VK_FORMAT_R8G8B8A8_SNORM;
    case (FFX_SURFACE_FORMAT_R8G8B8A8_SRGB):
        return VK_FORMAT_R8G8B8A8_SRGB;
    case (FFX_SURFACE_FORMAT_B8G8R8A8_TYPELESS):
        return VK_FORMAT_B8G8R8A8_UNORM;
    case (FFX_SURFACE_FORMAT_B8G8R8A8_UNORM):
        return VK_FORMAT_B8G8R8A8_UNORM;
    case (FFX_SURFACE_FORMAT_B8G8R8A8_SRGB):
        return VK_FORMAT_B8G8R8A8_SRGB;
    case (FFX_SURFACE_FORMAT_R11G11B10_FLOAT):
        return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case (FFX_SURFACE_FORMAT_R10G10B10A2_UNORM):
        return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case (FFX_SURFACE_FORMAT_B10G10R10A2_UNORM):
        return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    case (FFX_SURFACE_FORMAT_R16G16_FLOAT):
        return VK_FORMAT_R16G16_SFLOAT;
    case (FFX_SURFACE_FORMAT_R16G16_UINT):
        return VK_FORMAT_R16G16_UINT;
    case (FFX_SURFACE_FORMAT_R16G16_SINT):
        return VK_FORMAT_R16G16_SINT;
    case (FFX_SURFACE_FORMAT_R16_FLOAT):
        return VK_FORMAT_R16_SFLOAT;
    case (FFX_SURFACE_FORMAT_R16_UINT):
        return VK_FORMAT_R16_UINT;
    case (FFX_SURFACE_FORMAT_R16_UNORM):
        return VK_FORMAT_R16_UNORM;
    case (FFX_SURFACE_FORMAT_R16_SNORM):
        return VK_FORMAT_R16_SNORM;
    case (FFX_SURFACE_FORMAT_R8_UNORM):
        return VK_FORMAT_R8_UNORM;
    case (FFX_SURFACE_FORMAT_R8_SNORM):
        return VK_FORMAT_R8_SNORM;
    case (FFX_SURFACE_FORMAT_R8G8_UNORM):
        return VK_FORMAT_R8G8_UNORM;
    case (FFX_SURFACE_FORMAT_R8G8_UINT):
        return VK_FORMAT_R8G8_UINT;
    case (FFX_SURFACE_FORMAT_R8G8_SINT):
        return VK_FORMAT_R8G8_SINT;
    case (FFX_SURFACE_FORMAT_R32_FLOAT):
        return VK_FORMAT_R32_SFLOAT;
    case (FFX_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP):
        return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;

    default:
        FFX_ASSERT_MESSAGE(false, "Format not yet supported");
        return VK_FORMAT_UNDEFINED;
    }
}

VkFormat ffxGetVKUAVFormatFromSurfaceFormat(FfxSurfaceFormat fmt)
{
    switch (fmt)
    {
    case (FFX_SURFACE_FORMAT_UNKNOWN):
        return VK_FORMAT_UNDEFINED;
    case (FFX_SURFACE_FORMAT_R32G32B32A32_TYPELESS):
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    case (FFX_SURFACE_FORMAT_R32G32B32A32_UINT):
        return VK_FORMAT_R32G32B32A32_UINT;
    case (FFX_SURFACE_FORMAT_R32G32B32A32_FLOAT):
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    case (FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT):
        return VK_FORMAT_R16G16B16A16_SFLOAT;
    case (FFX_SURFACE_FORMAT_R32G32B32_FLOAT):
        return VK_FORMAT_R32G32B32_SFLOAT;
    case (FFX_SURFACE_FORMAT_R32G32_FLOAT):
        return VK_FORMAT_R32G32_SFLOAT;
    case (FFX_SURFACE_FORMAT_R8_UINT):
        return VK_FORMAT_R8_UINT;
    case (FFX_SURFACE_FORMAT_R8_SINT):
        return VK_FORMAT_R8_SINT;
    case (FFX_SURFACE_FORMAT_R32_UINT):
        return VK_FORMAT_R32_UINT;
    case (FFX_SURFACE_FORMAT_R8G8B8A8_TYPELESS):
    case (FFX_SURFACE_FORMAT_R8G8B8A8_UNORM):
    case (FFX_SURFACE_FORMAT_R8G8B8A8_SRGB):
        return VK_FORMAT_R8G8B8A8_UNORM;
    case (FFX_SURFACE_FORMAT_R8G8B8A8_SNORM):
        return VK_FORMAT_R8G8B8A8_SNORM;
    case (FFX_SURFACE_FORMAT_B8G8R8A8_TYPELESS):
    case (FFX_SURFACE_FORMAT_B8G8R8A8_UNORM):
    case (FFX_SURFACE_FORMAT_B8G8R8A8_SRGB):
        return VK_FORMAT_B8G8R8A8_UNORM;
    case (FFX_SURFACE_FORMAT_R11G11B10_FLOAT):
        return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case (FFX_SURFACE_FORMAT_R10G10B10A2_UNORM):
        return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case (FFX_SURFACE_FORMAT_B10G10R10A2_UNORM):
        return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    case (FFX_SURFACE_FORMAT_R16G16_FLOAT):
        return VK_FORMAT_R16G16_SFLOAT;
    case (FFX_SURFACE_FORMAT_R16G16_UINT):
        return VK_FORMAT_R16G16_UINT;
    case (FFX_SURFACE_FORMAT_R16G16_SINT):
        return VK_FORMAT_R16G16_SINT;
    case (FFX_SURFACE_FORMAT_R16_FLOAT):
        return VK_FORMAT_R16_SFLOAT;
    case (FFX_SURFACE_FORMAT_R16_UINT):
        return VK_FORMAT_R16_UINT;
    case (FFX_SURFACE_FORMAT_R16_UNORM):
        return VK_FORMAT_R16_UNORM;
    case (FFX_SURFACE_FORMAT_R16_SNORM):
        return VK_FORMAT_R16_SNORM;
    case (FFX_SURFACE_FORMAT_R8_UNORM):
        return VK_FORMAT_R8_UNORM;
    case (FFX_SURFACE_FORMAT_R8_SNORM):
        return VK_FORMAT_R8_SNORM;
    case (FFX_SURFACE_FORMAT_R8G8_UNORM):
        return VK_FORMAT_R8G8_UNORM;
    case (FFX_SURFACE_FORMAT_R8G8_UINT):
        return VK_FORMAT_R8G8_UINT;
    case (FFX_SURFACE_FORMAT_R8G8_SINT):
        return VK_FORMAT_R8G8_SINT;
    case (FFX_SURFACE_FORMAT_R32_FLOAT):
        return VK_FORMAT_R32_SFLOAT;
    case (FFX_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP):
        return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;

    default:
        FFX_ASSERT_MESSAGE(false, "Format not yet supported");
        return VK_FORMAT_UNDEFINED;
    }
}

FfxSurfaceFormat ffxGetSurfaceFormatVK(VkFormat fmt)
{
    switch (fmt)
    {
    case VK_FORMAT_R32G32B32A32_SFLOAT:
        return FFX_SURFACE_FORMAT_R32G32B32A32_FLOAT;
    case VK_FORMAT_R32G32B32A32_UINT:
        return FFX_SURFACE_FORMAT_R32G32B32A32_UINT;
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        return FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    case VK_FORMAT_R32G32_SFLOAT:
        return FFX_SURFACE_FORMAT_R32G32_FLOAT;
    case VK_FORMAT_R32_UINT:
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_X8_D24_UNORM_PACK32:
        return FFX_SURFACE_FORMAT_R32_UINT;
    case VK_FORMAT_R8G8B8A8_UNORM:
        return FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8A8_SNORM:
        return FFX_SURFACE_FORMAT_R8G8B8A8_SNORM;
    case VK_FORMAT_R8G8B8A8_SRGB:
        return FFX_SURFACE_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_B8G8R8A8_UNORM:
        return FFX_SURFACE_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_SRGB:
        return FFX_SURFACE_FORMAT_B8G8R8A8_SRGB;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        return FFX_SURFACE_FORMAT_R11G11B10_FLOAT;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        return FFX_SURFACE_FORMAT_R10G10B10A2_UNORM;
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        return FFX_SURFACE_FORMAT_B10G10R10A2_UNORM;
    case VK_FORMAT_R16G16_SFLOAT:
        return FFX_SURFACE_FORMAT_R16G16_FLOAT;
    case VK_FORMAT_R16G16_UINT:
        return FFX_SURFACE_FORMAT_R16G16_UINT;
    case VK_FORMAT_R16G16_SINT:
        return FFX_SURFACE_FORMAT_R16G16_SINT;
    case VK_FORMAT_R16_SFLOAT:
        return FFX_SURFACE_FORMAT_R16_FLOAT;
    case VK_FORMAT_R16_UINT:
        return FFX_SURFACE_FORMAT_R16_UINT;
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_D16_UNORM:
    case VK_FORMAT_D16_UNORM_S8_UINT:
        return FFX_SURFACE_FORMAT_R16_UNORM;
    case VK_FORMAT_R16_SNORM:
        return FFX_SURFACE_FORMAT_R16_SNORM;
    case VK_FORMAT_R8_UNORM:
        return FFX_SURFACE_FORMAT_R8_UNORM;
    case VK_FORMAT_R8_SNORM:
        return FFX_SURFACE_FORMAT_R8_SNORM;
    case VK_FORMAT_R8_UINT:
    case VK_FORMAT_S8_UINT:
        return FFX_SURFACE_FORMAT_R8_UINT;
    case VK_FORMAT_R8G8_UNORM:
        return FFX_SURFACE_FORMAT_R8G8_UNORM;
    case VK_FORMAT_R8G8_UINT:
        return FFX_SURFACE_FORMAT_R8G8_UINT;
    case VK_FORMAT_R8G8_SINT:
        return FFX_SURFACE_FORMAT_R8G8_SINT;
    case VK_FORMAT_R32_SFLOAT:
    case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return FFX_SURFACE_FORMAT_R32_FLOAT;
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
        return FFX_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP;
    case VK_FORMAT_UNDEFINED:
        return FFX_SURFACE_FORMAT_UNKNOWN;

    default:
        // NOTE: we do not support typeless formats here
        FFX_ASSERT_MESSAGE(false, "Format not yet supported");
        return FFX_SURFACE_FORMAT_UNKNOWN;
    }
}

bool isDepthFormat(VkFormat format)
{
    switch (format)
    {
    case VK_FORMAT_D16_UNORM:
    case VK_FORMAT_X8_D24_UNORM_PACK32:
    case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D16_UNORM_S8_UINT:
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return true;

    default:
        return false;
    }
}

bool isStencilFormat(VkFormat format)
{
    switch (format)
    {
    case VK_FORMAT_S8_UINT:
    case VK_FORMAT_D16_UNORM_S8_UINT:
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return true;

    default:
        return false;
    }
}

VkDataGraphPipelineNodeConnectionTypeARM ffxGetVkOpticalFlowConnectionType(const FfxOpticalFlowConnectionType& connectionType)
{
    switch (connectionType)
    {
    case FFX_OPTICAL_FLOW_CONNECTION_INPUT:
        return VK_DATA_GRAPH_PIPELINE_NODE_CONNECTION_TYPE_OPTICAL_FLOW_INPUT_ARM;
    case FFX_OPTICAL_FLOW_CONNECTION_REFERENCE:
        return VK_DATA_GRAPH_PIPELINE_NODE_CONNECTION_TYPE_OPTICAL_FLOW_REFERENCE_ARM;
    case FFX_OPTICAL_FLOW_CONNECTION_HINT:
        return VK_DATA_GRAPH_PIPELINE_NODE_CONNECTION_TYPE_OPTICAL_FLOW_HINT_ARM;
    case FFX_OPTICAL_FLOW_CONNECTION_FLOW_VECTOR:
        return VK_DATA_GRAPH_PIPELINE_NODE_CONNECTION_TYPE_OPTICAL_FLOW_FLOW_VECTOR_ARM;
    case FFX_OPTICAL_FLOW_CONNECTION_COST:
        return VK_DATA_GRAPH_PIPELINE_NODE_CONNECTION_TYPE_OPTICAL_FLOW_COST_ARM;
    case FFX_OPTICAL_FLOW_CONNECTION_BACKWARD_FLOW_VECTOR:
    case FFX_OPTICAL_FLOW_CONNECTION_BACKWARD_COST:
    case FFX_OPTICAL_FLOW_CONNECTION_UNKNOWN:
    default:
        FFX_ASSERT_MESSAGE(false, "Unknown/unsupported optical flow connection type");
        return VK_DATA_GRAPH_PIPELINE_NODE_CONNECTION_TYPE_MAX_ENUM_ARM;
    }
}

VkDataGraphOpticalFlowPerformanceLevelARM ffxGetVkOpticalFlowPerformanceLevel(const FfxOpticalFlowPerformanceLevel& performanceLevel)
{
    switch (performanceLevel)
    {
    case FFX_OPTICAL_FLOW_PERFORMANCE_LEVEL_SLOW:
        return VK_DATA_GRAPH_OPTICAL_FLOW_PERFORMANCE_LEVEL_SLOW_ARM;
    case FFX_OPTICAL_FLOW_PERFORMANCE_LEVEL_MEDIUM:
        return VK_DATA_GRAPH_OPTICAL_FLOW_PERFORMANCE_LEVEL_MEDIUM_ARM;
    case FFX_OPTICAL_FLOW_PERFORMANCE_LEVEL_FAST:
        return VK_DATA_GRAPH_OPTICAL_FLOW_PERFORMANCE_LEVEL_FAST_ARM;
    case FFX_OPTICAL_FLOW_PERFORMANCE_LEVEL_UNKNOWN:
    default:
        return VK_DATA_GRAPH_OPTICAL_FLOW_PERFORMANCE_LEVEL_UNKNOWN_ARM;
    }
}

VkDataGraphOpticalFlowGridSizeFlagsARM ffxGetVkOpticalFlowGridSize(const FfxOpticalFlowGridSize& gridSize)
{
    static_assert(static_cast<uint32_t>(FFX_OPTICAL_FLOW_GRID_SIZE_UNKNOWN) == static_cast<uint32_t>(VK_DATA_GRAPH_OPTICAL_FLOW_GRID_SIZE_UNKNOWN_ARM));
    static_assert(static_cast<uint32_t>(FFX_OPTICAL_FLOW_GRID_SIZE_1X1) == static_cast<uint32_t>(VK_DATA_GRAPH_OPTICAL_FLOW_GRID_SIZE_1X1_BIT_ARM));
    static_assert(static_cast<uint32_t>(FFX_OPTICAL_FLOW_GRID_SIZE_2X2) == static_cast<uint32_t>(VK_DATA_GRAPH_OPTICAL_FLOW_GRID_SIZE_2X2_BIT_ARM));
    static_assert(static_cast<uint32_t>(FFX_OPTICAL_FLOW_GRID_SIZE_4X4) == static_cast<uint32_t>(VK_DATA_GRAPH_OPTICAL_FLOW_GRID_SIZE_4X4_BIT_ARM));
    static_assert(static_cast<uint32_t>(FFX_OPTICAL_FLOW_GRID_SIZE_8X8) == static_cast<uint32_t>(VK_DATA_GRAPH_OPTICAL_FLOW_GRID_SIZE_8X8_BIT_ARM));

    return static_cast<VkDataGraphOpticalFlowGridSizeFlagsARM>(gridSize);
}

uint32_t ffxGetVkOpticalFlowExecuteFlags(const uint32_t executeFlags)
{
    uint32_t flags = 0;
    if (executeFlags & FFX_DATA_GRAPH_OPTICAL_FLOW_EXECUTE_DISABLE_TEMPORAL_HINTS)
    {
        flags |= VK_DATA_GRAPH_OPTICAL_FLOW_EXECUTE_DISABLE_TEMPORAL_HINTS_BIT_ARM;
    }
    if (executeFlags & FFX_DATA_GRAPH_OPTICAL_FLOW_EXECUTE_INPUT_UNCHANGED)
    {
        flags |= VK_DATA_GRAPH_OPTICAL_FLOW_EXECUTE_INPUT_UNCHANGED_BIT_ARM;
    }
    if (executeFlags & FFX_DATA_GRAPH_OPTICAL_FLOW_EXECUTE_REFERENCE_UNCHANGED)
    {
        flags |= VK_DATA_GRAPH_OPTICAL_FLOW_EXECUTE_REFERENCE_UNCHANGED_BIT_ARM;
    }
    if (executeFlags & FFX_DATA_GRAPH_OPTICAL_FLOW_EXECUTE_INPUT_IS_PREVIOUS_REFERENCE)
    {
        flags |= VK_DATA_GRAPH_OPTICAL_FLOW_EXECUTE_INPUT_IS_PREVIOUS_REFERENCE_BIT_ARM;
    }
    if (executeFlags & FFX_DATA_GRAPH_OPTICAL_FLOW_EXECUTE_REFERENCE_IS_PREVIOUS_INPUT)
    {
        flags |= VK_DATA_GRAPH_OPTICAL_FLOW_EXECUTE_REFERENCE_IS_PREVIOUS_INPUT_BIT_ARM;
    }
    return flags;
}

// For tensor aliased images, we need to ensure that the format is compatible with the number of channels and bits per pixel.
// If the format is not supported, we return VK_FORMAT_UNDEFINED.
VkFormat ffxGetVkFormatForTensorAliasedImage(FfxSurfaceFormat tensorFormat, const uint64_t channel)
{
    VkFormat vkTensorFormat = ffxGetVkFormatFromSurfaceFormat(tensorFormat);

    // NOTE:
    // For 1 byte per pixel formats, we use the SNORM version of the format, even though the underlying tensor data is SINT.
    // This is to allow hardware sampling using a linear sampler (linear sampling not allowed with R8_SINT format).
    // The sampled SNORM value will be dequantized to a float value in the shader taking into consideration the implicit conversion from SINT.

    if (channel == 4)
    {
        switch (vkTensorFormat)
        {
        case VK_FORMAT_R32_SFLOAT:
            return VK_FORMAT_R32G32B32A32_SFLOAT;
        case VK_FORMAT_R8_SINT:
            return VK_FORMAT_R8G8B8A8_SNORM;
        default:
            FFX_ASSERT_MESSAGE(false, "Tensor format not yet supported");
            return VK_FORMAT_UNDEFINED;
        }
    }
    else if (channel == 1)
    {
        switch (vkTensorFormat)
        {
        case VK_FORMAT_R32_SFLOAT:
            return VK_FORMAT_R32_SFLOAT;
        case VK_FORMAT_R8_SINT:
            return VK_FORMAT_R8_SNORM;
        default:
            FFX_ASSERT_MESSAGE(false, "Tensor format not yet supported");
            return VK_FORMAT_UNDEFINED;
        }
    }
    else
    {
        FFX_ASSERT_MESSAGE(false, "Dimensions of tensor not yet supported in image aliasing.");
        return VK_FORMAT_UNDEFINED;
    }
}

VkImageAspectFlags getImageViewAspect(FfxResourceUsage usage)
{
    // Image views and single-aspect copy regions must select only one aspect on combined depth/stencil images.
    if (FFX_CONTAINS_FLAG(usage, FFX_RESOURCE_USAGE_DEPTHTARGET))
        return VK_IMAGE_ASPECT_DEPTH_BIT;
    if (FFX_CONTAINS_FLAG(usage, FFX_RESOURCE_USAGE_STENCILTARGET))
        return VK_IMAGE_ASPECT_STENCIL_BIT;
    return VK_IMAGE_ASPECT_COLOR_BIT;
}

VkImageAspectFlags getImageBarrierAspect(FfxResourceUsage usage)
{
    // Image memory barriers using combined layouts must include both depth and stencil aspects when both exist.
    VkImageAspectFlags aspect = 0;
    if (FFX_CONTAINS_FLAG(usage, FFX_RESOURCE_USAGE_DEPTHTARGET))
        aspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (FFX_CONTAINS_FLAG(usage, FFX_RESOURCE_USAGE_STENCILTARGET))
        aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
    return aspect != 0 ? aspect : VK_IMAGE_ASPECT_COLOR_BIT;
}

VkFormat getVkFormatFromSurfaceFormatAndUsage(FfxSurfaceFormat fmt, FfxResourceUsage usage)
{
    VkFormat format     = ffxGetVkFormatFromSurfaceFormat(fmt);
    bool     hasDepth   = FFX_CONTAINS_FLAG(usage, FFX_RESOURCE_USAGE_DEPTHTARGET);
    bool     hasStencil = FFX_CONTAINS_FLAG(usage, FFX_RESOURCE_USAGE_STENCILTARGET);
    if (hasDepth || hasStencil)
    {
        switch (fmt)
        {
        case FFX_SURFACE_FORMAT_R16_UNORM:
        {
            if (hasDepth && hasStencil)
                return VK_FORMAT_D16_UNORM_S8_UINT;
            else if (hasDepth)
                return VK_FORMAT_D16_UNORM;
            // stencil only doesn't exist
            break;
        }
        case FFX_SURFACE_FORMAT_R32_FLOAT:
        {
            if (hasDepth && hasStencil)
                return VK_FORMAT_D32_SFLOAT_S8_UINT;
            else if (hasDepth)
                return VK_FORMAT_D32_SFLOAT;
            // stencil only doesn't exist
            break;
        }
        case FFX_SURFACE_FORMAT_R32_UINT:
        {
            if (hasDepth && hasStencil)
                return VK_FORMAT_D24_UNORM_S8_UINT;
            else if (hasDepth)
                return VK_FORMAT_X8_D24_UNORM_PACK32;
            // stencil only doesn't exist
            break;
        }
        case FFX_SURFACE_FORMAT_R8_UINT:
        {
            if (hasStencil)
                return VK_FORMAT_S8_UINT;
            break;
        }
        default:
            break;
        }
    }

    return format;
}

VkImageUsageFlags getVKImageCreateUsageFlagsFromResourceUsage(FfxResourceUsage flags)
{
    VkImageUsageFlags ret = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (FFX_CONTAINS_FLAG(flags, FFX_RESOURCE_USAGE_RENDERTARGET))
        ret |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (FFX_CONTAINS_FLAG(flags, FFX_RESOURCE_USAGE_DEPTHTARGET) || FFX_CONTAINS_FLAG(flags, FFX_RESOURCE_USAGE_STENCILTARGET))
        ret |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (FFX_CONTAINS_FLAG(flags, FFX_RESOURCE_USAGE_UAV))
        ret |= VK_IMAGE_USAGE_STORAGE_BIT;
    return ret;
}

FfxResourceDescription ffxGetBufferResourceDescriptionVK(const VkBuffer           buffer,
                                                         const VkBufferCreateInfo createInfo,
                                                         FfxResourceUsage         additionalUsages /*=FFX_RESOURCE_USAGE_READ_ONLY*/)
{
    FfxResourceDescription resourceDescription = {};

    // This is valid
    if (buffer == VK_NULL_HANDLE)
        return resourceDescription;

    resourceDescription.flags  = FFX_RESOURCE_FLAGS_NONE;
    resourceDescription.usage  = additionalUsages;
    resourceDescription.size   = (uint32_t)createInfo.size;
    resourceDescription.stride = 0;
    resourceDescription.format = FFX_SURFACE_FORMAT_UNKNOWN;

    if (FFX_CONTAINS_FLAG(createInfo.usage, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT))
        resourceDescription.usage = (FfxResourceUsage)(resourceDescription.usage | FFX_RESOURCE_USAGE_UAV);
    if (FFX_CONTAINS_FLAG(createInfo.usage, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT))
        resourceDescription.usage = (FfxResourceUsage)(resourceDescription.usage | FFX_RESOURCE_USAGE_INDIRECT);

    // What should we initialize this to?? No case for this yet
    resourceDescription.depth    = 0;
    resourceDescription.mipCount = 0;

    // Set the type
    resourceDescription.type = FFX_RESOURCE_TYPE_BUFFER;

    return resourceDescription;
}

FfxResourceDescription ffxGetImageResourceDescriptionVK(const VkImage           image,
                                                        const VkImageCreateInfo createInfo,
                                                        FfxResourceUsage        additionalUsages /*=FFX_RESOURCE_USAGE_READ_ONLY*/)
{
    FfxResourceDescription resourceDescription = {};

    // This is valid
    if (image == VK_NULL_HANDLE)
        return resourceDescription;

    // Set flags properly for resource registration
    resourceDescription.flags = FFX_RESOURCE_FLAGS_NONE;
    resourceDescription.usage = FFX_RESOURCE_USAGE_READ_ONLY;

    // Check for depth and stencil use
    if (isDepthFormat(createInfo.format))
        resourceDescription.usage = (FfxResourceUsage)(resourceDescription.usage | FFX_RESOURCE_USAGE_DEPTHTARGET);
    if (isStencilFormat(createInfo.format))
        resourceDescription.usage = (FfxResourceUsage)(resourceDescription.usage | FFX_RESOURCE_USAGE_STENCILTARGET);

    // Unordered access use
    if (FFX_CONTAINS_FLAG(createInfo.usage, VK_IMAGE_USAGE_STORAGE_BIT))
        resourceDescription.usage = (FfxResourceUsage)(resourceDescription.usage | FFX_RESOURCE_USAGE_UAV);
    if (FFX_CONTAINS_FLAG(createInfo.usage, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
        // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): Resource usage is a bitmask; combined flags are valid.
        resourceDescription.usage = static_cast<FfxResourceUsage>(resourceDescription.usage | FFX_RESOURCE_USAGE_RENDERTARGET);

    // Resource-specific supplemental use flags
    resourceDescription.usage = (FfxResourceUsage)(resourceDescription.usage | additionalUsages);

    resourceDescription.width    = createInfo.extent.width;
    resourceDescription.height   = createInfo.extent.height;
    resourceDescription.mipCount = createInfo.mipLevels;
    resourceDescription.format   = ffxGetSurfaceFormatVK(createInfo.format);

    // if the mutable flag is present, assume that the real format is sRGB
    if (FFX_CONTAINS_FLAG(createInfo.flags, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT))
        resourceDescription.format = ffxGetSurfaceFormatToGamma(resourceDescription.format);

    switch (createInfo.imageType)
    {
    case VK_IMAGE_TYPE_1D:
        resourceDescription.depth = createInfo.arrayLayers;
        resourceDescription.type  = FFX_RESOURCE_TYPE_TEXTURE1D;
        break;
    case VK_IMAGE_TYPE_2D:
        resourceDescription.depth = createInfo.arrayLayers;
        if (FFX_CONTAINS_FLAG(additionalUsages, FFX_RESOURCE_USAGE_ARRAYVIEW))
            resourceDescription.type = FFX_RESOURCE_TYPE_TEXTURE2D;
        else if (FFX_CONTAINS_FLAG(createInfo.flags, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT))
            resourceDescription.type = FFX_RESOURCE_TYPE_TEXTURE_CUBE;
        else
            resourceDescription.type = FFX_RESOURCE_TYPE_TEXTURE2D;
        break;
    case VK_IMAGE_TYPE_3D:
        resourceDescription.depth = createInfo.extent.depth;
        resourceDescription.type  = FFX_RESOURCE_TYPE_TEXTURE3D;
        break;
    default:
        FFX_ASSERT_MESSAGE(false, "FFXInterface: VK: Unsupported texture dimension requested. Please implement.");
        break;
    }

    return resourceDescription;
}

FfxErrorCode allocateDeviceMemory(BackendContext_VK*           backendContext,
                                  VkMemoryRequirements         memRequirements,
                                  VkMemoryPropertyFlags        requiredMemoryProperties,
                                  BackendContext_VK::Resource* backendResource)
{
    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize  = memRequirements.size;
    allocInfo.memoryTypeIndex = findMemoryTypeIndex(backendContext, memRequirements, requiredMemoryProperties, backendResource->memoryProperties);

    if (allocInfo.memoryTypeIndex == UINT32_MAX)
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "failed to find a compatible memory type");
    }

    VkResult result = VulkanWrapper().vkAllocateMemory(backendContext->device, &allocInfo, nullptr, &backendResource->deviceMemory);

    if (result != VK_SUCCESS)
    {
        switch (result)
        {
        case (VK_ERROR_OUT_OF_HOST_MEMORY):
        case (VK_ERROR_OUT_OF_DEVICE_MEMORY):
            return ffxLogError(FFX_ERROR_OUT_OF_MEMORY, "vkAllocateMemory ran out of host or device memory");
        default:
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkAllocateMemory returned an unexpected error");
        }
    }

    return FFX_OK;
}

void setVKObjectName(VkDevice device, VkObjectType objectType, uint64_t object, const char* name)
{
    if (!VulkanWrapper().vkSetDebugUtilsObjectNameEXT)
    {
        return;
    }

    VkDebugUtilsObjectNameInfoEXT s{VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT, nullptr, objectType, object, name};
    VulkanWrapper().vkSetDebugUtilsObjectNameEXT(device, &s);
}

uint32_t getDynamicResourcesStartIndex(uint32_t effectContextId)
{
    // dynamic resources are tracked from the max index
    return (effectContextId * FFX_MAX_RESOURCE_COUNT) + FFX_MAX_RESOURCE_COUNT - 1;
}
uint32_t getDynamicResourceViewsStartIndex(uint32_t effectContextId, uint32_t frameIndex)
{
    // dynamic resource views are tracked from the max index
    return (effectContextId * FFX_MAX_QUEUED_FRAMES * FFX_MAX_RESOURCE_COUNT * 2) + (frameIndex * FFX_MAX_RESOURCE_COUNT * 2) + (FFX_MAX_RESOURCE_COUNT * 2) -
           1;
}

void destroyDynamicViews(BackendContext_VK* backendContext, uint32_t effectContextId, uint32_t frameIndex)
{
    BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[effectContextId];

    // Release image views for dynamic resources
    const uint32_t dynamicResourceViewIndexStart = getDynamicResourceViewsStartIndex(effectContextId, frameIndex);
    for (uint32_t dynamicViewIndex = effectContext.nextDynamicResourceView[frameIndex] + 1; dynamicViewIndex <= dynamicResourceViewIndexStart;
         ++dynamicViewIndex)
    {
        VulkanWrapper().vkDestroyImageView(backendContext->device, backendContext->pResourceViews[dynamicViewIndex].imageView, VK_NULL_HANDLE);
        backendContext->pResourceViews[dynamicViewIndex].imageView = VK_NULL_HANDLE;
    }
    effectContext.nextDynamicResourceView[frameIndex] = dynamicResourceViewIndexStart;
}

VkAccessFlags2 getVKAccessFlagsFromResourceState(FfxResourceStates state)
{
    switch (state)
    {
    case (FFX_RESOURCE_STATE_COMMON):
        return VK_ACCESS_2_NONE;
    case (FFX_RESOURCE_STATE_GENERIC_READ):
        return VK_ACCESS_2_SHADER_READ_BIT;
    case (FFX_RESOURCE_STATE_GENERIC_UAV):
    case (FFX_RESOURCE_STATE_COMPUTE_UAV):
    case (FFX_RESOURCE_STATE_PIXEL_UAV):
        return VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
    case (FFX_RESOURCE_STATE_COMPUTE_READ):
    case (FFX_RESOURCE_STATE_PIXEL_READ):
    case (FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ):
        return VK_ACCESS_2_SHADER_READ_BIT;
    case FFX_RESOURCE_STATE_COPY_SRC:
        return VK_ACCESS_2_TRANSFER_READ_BIT;
    case FFX_RESOURCE_STATE_COPY_DEST:
        return VK_ACCESS_2_TRANSFER_WRITE_BIT;
    case FFX_RESOURCE_STATE_INDIRECT_ARGUMENT:
        return VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
    case FFX_RESOURCE_STATE_PRESENT:
        return VK_ACCESS_2_NONE;
    case FFX_RESOURCE_STATE_RENDER_TARGET:
        return VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT;
    case FFX_RESOURCE_STATE_DATA_GRAPH_READ:
    case FFX_RESOURCE_STATE_DATA_GRAPH_TEXTURE_READ:
        return VK_ACCESS_2_DATA_GRAPH_READ_BIT_ARM;
    case FFX_RESOURCE_STATE_DATA_GRAPH_WRITE:
    case FFX_RESOURCE_STATE_DATA_GRAPH_TEXTURE_WRITE:
        return VK_ACCESS_2_DATA_GRAPH_WRITE_BIT_ARM;
    case FFX_RESOURCE_STATE_DEPTH_ATTACHEMENT:
        return VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    case FFX_RESOURCE_STATE_DEPTH_STENCIL_READ:
        return VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT;
    default:
        FFX_ASSERT_MESSAGE(false, "State flag not yet supported");
        return VK_ACCESS_2_SHADER_READ_BIT;
    }
}

VkPipelineStageFlags2 getVKPipelineStageFlagsFromResourceState(FfxResourceStates state)
{
    switch (state)
    {
    case (FFX_RESOURCE_STATE_COMMON):
    case (FFX_RESOURCE_STATE_GENERIC_READ):
    case (FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ):
    case (FFX_RESOURCE_STATE_GENERIC_UAV):
        return VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    case (FFX_RESOURCE_STATE_PIXEL_UAV):
        return VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    case (FFX_RESOURCE_STATE_COMPUTE_UAV):
    case (FFX_RESOURCE_STATE_COMPUTE_READ):
        return VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    case (FFX_RESOURCE_STATE_PIXEL_READ):
        return VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    case (FFX_RESOURCE_STATE_INDIRECT_ARGUMENT):
        return VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
    case FFX_RESOURCE_STATE_COPY_SRC:
    case FFX_RESOURCE_STATE_COPY_DEST:
        return VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    case FFX_RESOURCE_STATE_PRESENT:
        return VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
    case FFX_RESOURCE_STATE_RENDER_TARGET:
        return VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    case FFX_RESOURCE_STATE_DATA_GRAPH_READ:
    case FFX_RESOURCE_STATE_DATA_GRAPH_WRITE:
    case FFX_RESOURCE_STATE_DATA_GRAPH_TEXTURE_READ:
    case FFX_RESOURCE_STATE_DATA_GRAPH_TEXTURE_WRITE:
        return VK_PIPELINE_STAGE_2_DATA_GRAPH_BIT_ARM;
    case (FFX_RESOURCE_STATE_DEPTH_ATTACHEMENT):
        return VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    case (FFX_RESOURCE_STATE_DEPTH_STENCIL_READ):
        return VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    default:
        FFX_ASSERT_MESSAGE(false, "Pipeline stage flag not yet supported");
        return VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    }
}

VkImageLayout getVKImageLayoutFromResourceState(FfxResourceStates state)
{
    switch (state)
    {
    case (FFX_RESOURCE_STATE_COMMON):
        return VK_IMAGE_LAYOUT_GENERAL;
    case (FFX_RESOURCE_STATE_GENERIC_READ):
        return VK_IMAGE_LAYOUT_GENERAL;
    case (FFX_RESOURCE_STATE_GENERIC_UAV):
    case (FFX_RESOURCE_STATE_COMPUTE_UAV):
    case (FFX_RESOURCE_STATE_PIXEL_UAV):
        return VK_IMAGE_LAYOUT_GENERAL;
    case (FFX_RESOURCE_STATE_COMPUTE_READ):
    case (FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ):
    case (FFX_RESOURCE_STATE_PIXEL_READ):
        return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    case FFX_RESOURCE_STATE_COPY_SRC:
        return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    case FFX_RESOURCE_STATE_COPY_DEST:
        return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    case FFX_RESOURCE_STATE_PRESENT:
        return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    case FFX_RESOURCE_STATE_RENDER_TARGET:
        return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    case FFX_RESOURCE_STATE_DATA_GRAPH_READ:
    case FFX_RESOURCE_STATE_DATA_GRAPH_WRITE:
        return VK_IMAGE_LAYOUT_TENSOR_ALIASING_ARM;
    case FFX_RESOURCE_STATE_DATA_GRAPH_TEXTURE_READ:
        // Plain texture sampled by the data graph: matches the SHADER_READ_ONLY_OPTIMAL layout declared
        // in the data graph pipeline resource info and the SRV descriptor image info.
        return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    case FFX_RESOURCE_STATE_DATA_GRAPH_TEXTURE_WRITE:
        // Plain texture written as a storage image by the data graph: matches the GENERAL layout used by the UAV descriptor.
        return VK_IMAGE_LAYOUT_GENERAL;
    case FFX_RESOURCE_STATE_DEPTH_ATTACHEMENT:
        return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    case FFX_RESOURCE_STATE_DEPTH_STENCIL_READ:
        return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    case FFX_RESOURCE_STATE_INDIRECT_ARGUMENT:
        // this case is for buffers
    default:
        FFX_ASSERT_MESSAGE(false, "Image layout flag not yet supported");
        return VK_IMAGE_LAYOUT_GENERAL;
    }
}

void setupImageViewForSRV(VkImageViewCreateInfo&      imageViewCreateInfo,
                          VkImageViewUsageCreateInfo& imageViewUsageCreateInfo,
                          FfxResourceDescription      resourceDescription)
{
    if (ffxIsSurfaceFormatSRGB(resourceDescription.format) && FFX_CONTAINS_FLAG(resourceDescription.usage, FFX_RESOURCE_USAGE_UAV))
    {
        // mutable is only for sRGB textures that will need a storage
        imageViewUsageCreateInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO;
        imageViewUsageCreateInfo.pNext = nullptr;
        imageViewUsageCreateInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        imageViewCreateInfo.pNext      = &imageViewUsageCreateInfo;
    }
}

void copyResourceState(BackendContext_VK::Resource* backendResource, const FfxResource* inFfxResource)
{
    FfxResourceStates state = inFfxResource->state;

    // copy the new states
    backendResource->initialState             = state;
    backendResource->currentState             = state;
    backendResource->undefinedStateOwnerIndex = 0;
    backendResource->undefined                = false;
    backendResource->dynamic                  = true;

    // If the internal resource state is undefined, that means we are importing a resource that
    // has not yet been initialized, so tag the resource as undefined so we can transition it accordingly.
    if (backendResource->resourceDescription.flags & FFX_RESOURCE_FLAGS_UNDEFINED)
    {
        backendResource->undefined                 = true;
        backendResource->resourceDescription.flags = (FfxResourceFlags)((int)backendResource->resourceDescription.flags & ~FFX_RESOURCE_FLAGS_UNDEFINED);
    }
}

uint32_t findUndefinedResourceOwner(const BackendContext_VK* backendContext, VkImage image)
{
    // This lookup only runs when an undefined image is imported. The resulting index keeps
    // barrier recording and subsequent exports constant-time.
    for (uint32_t contextId = 0; contextId < backendContext->maxEffectContexts; ++contextId)
    {
        const BackendContext_VK::EffectContext& ownerContext = backendContext->pEffectContexts[contextId];
        if (!ownerContext.active)
            continue;

        const uint32_t firstResource = contextId * FFX_MAX_RESOURCE_COUNT + 1;
        for (uint32_t resourceIndex = firstResource; resourceIndex < ownerContext.nextStaticResource; ++resourceIndex)
        {
            const BackendContext_VK::Resource& resource = backendContext->pResources[resourceIndex];
            if (resource.resourceDescription.type != FFX_RESOURCE_TYPE_BUFFER && resource.resourceDescription.type != FFX_RESOURCE_TYPE_TENSOR &&
                resource.imageResource == image)
            {
                return resourceIndex;
            }
        }
    }

    return 0;
}

BackendContext_VK::Resource& getUndefinedResourceOwner(BackendContext_VK* backendContext, BackendContext_VK::Resource& resource)
{
    if (resource.undefined && resource.undefinedStateOwnerIndex != 0)
    {
        FFX_ASSERT(resource.undefinedStateOwnerIndex < backendContext->maxEffectContexts * FFX_MAX_RESOURCE_COUNT);
        BackendContext_VK::Resource& owner = backendContext->pResources[resource.undefinedStateOwnerIndex];
        if (!owner.dynamic && owner.resourceDescription.type != FFX_RESOURCE_TYPE_BUFFER && owner.resourceDescription.type != FFX_RESOURCE_TYPE_TENSOR &&
            owner.imageResource == resource.imageResource)
        {
            return owner;
        }
    }

    return resource;
}

void beginMarkerVK(BackendContext_VK* backendContext, VkCommandBuffer commandBuffer, const char* label)
{
    if (VulkanWrapper().vkCmdBeginDebugUtilsLabelEXT == nullptr)
    {
        // Debug markers are not supported, so we return early.
        return;
    }

    VkDebugUtilsLabelEXT debugLabel = {};
    debugLabel.sType                = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
    debugLabel.pNext                = nullptr;
    debugLabel.pLabelName           = label;

    // not to saturated red
    debugLabel.color[0] = 1.0f;
    debugLabel.color[1] = 0.14f;
    debugLabel.color[2] = 0.14f;
    debugLabel.color[3] = 1.0f;
    VulkanWrapper().vkCmdBeginDebugUtilsLabelEXT(commandBuffer, &debugLabel);
}

void endMarkerVK(BackendContext_VK* backendContext, VkCommandBuffer commandBuffer)
{
    if (VulkanWrapper().vkCmdEndDebugUtilsLabelEXT == nullptr)
    {
        // Debug markers are not supported, so we return early.
        return;
    }

    VulkanWrapper().vkCmdEndDebugUtilsLabelEXT(commandBuffer);
}

void flushBarriers(BackendContext_VK* backendContext, VkCommandBuffer vkCommandBuffer);

void addBarrier(BackendContext_VK* backendContext, VkCommandBuffer vkCommandBuffer, FfxResourceInternal* resource, FfxResourceStates newState)
{
    FFX_ASSERT(NULL != backendContext);
    FFX_ASSERT(NULL != resource);
    FFX_ASSERT(NULL != vkCommandBuffer);
    FFX_ASSERT(backendContext->scheduledBufferBarrierCount <= FFX_MAX_BARRIERS);
    FFX_ASSERT(backendContext->scheduledImageBarrierCount <= FFX_MAX_BARRIERS);
    FFX_ASSERT(backendContext->scheduledTensorBarrierCount <= FFX_MAX_BARRIERS);

    // Each resource adds at most one barrier of each kind, including its aliases.
    // Reserve the entire transition before appending so aliases stay in the same batch.
    if (backendContext->scheduledBufferBarrierCount == FFX_MAX_BARRIERS || backendContext->scheduledImageBarrierCount == FFX_MAX_BARRIERS ||
        backendContext->scheduledTensorBarrierCount == FFX_MAX_BARRIERS)
    {
        flushBarriers(backendContext, vkCommandBuffer);
    }

    BackendContext_VK::Resource& ffxResource    = backendContext->pResources[resource->internalIndex];
    FfxResourceStates&           curState       = ffxResource.currentState;
    BackendContext_VK::Resource& undefinedOwner = getUndefinedResourceOwner(backendContext, ffxResource);
    const bool                   undefined      = undefinedOwner.undefined;

    auto addBufferBarrier = [&](VkBuffer buffer) {
        VkBufferMemoryBarrier2* barrier = &backendContext->bufferMemoryBarriers[backendContext->scheduledBufferBarrierCount];

        barrier->sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        barrier->pNext               = nullptr;
        barrier->srcStageMask        = getVKPipelineStageFlagsFromResourceState(curState);
        barrier->srcAccessMask       = getVKAccessFlagsFromResourceState(curState);
        barrier->dstStageMask        = getVKPipelineStageFlagsFromResourceState(newState);
        barrier->dstAccessMask       = getVKAccessFlagsFromResourceState(newState);
        barrier->srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier->buffer              = buffer;
        barrier->offset              = 0;
        barrier->size                = VK_WHOLE_SIZE;

        ++backendContext->scheduledBufferBarrierCount;
    };

    auto addImageBarrier = [&](VkImage image) {
        VkImageMemoryBarrier2* barrier = &backendContext->imageMemoryBarriers[backendContext->scheduledImageBarrierCount];

        VkImageSubresourceRange range;
        range.aspectMask     = getImageBarrierAspect(ffxResource.resourceDescription.usage);
        range.baseMipLevel   = 0;
        range.levelCount     = VK_REMAINING_MIP_LEVELS;
        range.baseArrayLayer = 0;
        range.layerCount     = VK_REMAINING_ARRAY_LAYERS;

        barrier->sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        barrier->pNext               = nullptr;
        barrier->srcStageMask        = getVKPipelineStageFlagsFromResourceState(curState);
        barrier->srcAccessMask       = getVKAccessFlagsFromResourceState(curState);
        barrier->dstStageMask        = getVKPipelineStageFlagsFromResourceState(newState);
        barrier->dstAccessMask       = getVKAccessFlagsFromResourceState(newState);
        barrier->oldLayout           = undefined ? VK_IMAGE_LAYOUT_UNDEFINED : getVKImageLayoutFromResourceState(curState);
        barrier->newLayout           = getVKImageLayoutFromResourceState(newState);
        barrier->srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier->image               = image;
        barrier->subresourceRange    = range;

        ++backendContext->scheduledImageBarrierCount;
    };

    if (ffxResource.resourceDescription.type == FFX_RESOURCE_TYPE_BUFFER)
    {
        addBufferBarrier(ffxResource.bufferResource);
    }
    else if (ffxResource.resourceDescription.type == FFX_RESOURCE_TYPE_TENSOR)
    {
        // Tensor barrier
        VkTensorARM               vkResource = ffxResource.tensorResource;
        VkTensorMemoryBarrierARM* barrier    = &backendContext->tensorMemoryBarriers[backendContext->scheduledTensorBarrierCount];

        barrier->sType               = VK_STRUCTURE_TYPE_TENSOR_MEMORY_BARRIER_ARM;
        barrier->pNext               = nullptr;
        barrier->srcStageMask        = getVKPipelineStageFlagsFromResourceState(curState);
        barrier->srcAccessMask       = getVKAccessFlagsFromResourceState(curState);
        barrier->dstStageMask        = getVKPipelineStageFlagsFromResourceState(newState);
        barrier->dstAccessMask       = getVKAccessFlagsFromResourceState(newState);
        barrier->srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier->tensor              = vkResource;

        ++backendContext->scheduledTensorBarrierCount;

        const auto flags         = ffxResource.resourceDescription.flags;
        const bool imageAliased  = (flags & FFX_RESOURCE_FLAGS_IMAGE_ALIASED) == FFX_RESOURCE_FLAGS_IMAGE_ALIASED;
        const bool bufferAliased = (flags & FFX_RESOURCE_FLAGS_BUFFER_ALIASED) == FFX_RESOURCE_FLAGS_BUFFER_ALIASED;

        if (imageAliased && ffxResource.aliasedTensorImageResource != VK_NULL_HANDLE)
        {
            addImageBarrier(ffxResource.aliasedTensorImageResource);
        }

        if (bufferAliased && ffxResource.aliasedTensorBufferResource != VK_NULL_HANDLE)
        {
            addBufferBarrier(ffxResource.aliasedTensorBufferResource);
        }
    }
    else
    {
        addImageBarrier(ffxResource.imageResource);

        if (ffxResource.aliasedBufferResource != VK_NULL_HANDLE)
        {
            addBufferBarrier(ffxResource.aliasedBufferResource);
        }
    }

    curState = newState;

    undefinedOwner.undefined = false;
    ffxResource.undefined    = false;
}

void flushBarriers(BackendContext_VK* backendContext, VkCommandBuffer vkCommandBuffer)
{
    FFX_ASSERT(NULL != backendContext);
    FFX_ASSERT(NULL != vkCommandBuffer);

    uint32_t totalCount =
        backendContext->scheduledImageBarrierCount + backendContext->scheduledBufferBarrierCount + backendContext->scheduledTensorBarrierCount;
    if (totalCount)
    {
        const VkTensorDependencyInfoARM tensorDependencyInfo = {VK_STRUCTURE_TYPE_TENSOR_DEPENDENCY_INFO_ARM,
                                                                nullptr,
                                                                static_cast<uint32_t>(backendContext->scheduledTensorBarrierCount),
                                                                backendContext->tensorMemoryBarriers};

        const VkDependencyInfo dependencyInfo = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                                 backendContext->scheduledTensorBarrierCount != 0 ? &tensorDependencyInfo : NULL,
                                                 0,        // Scatter and texture reads can cross framebuffer regions.
                                                 0,        // memoryBarrierCount
                                                 nullptr,  // pMemoryBarriers
                                                 backendContext->scheduledBufferBarrierCount,
                                                 backendContext->bufferMemoryBarriers,
                                                 backendContext->scheduledImageBarrierCount,
                                                 backendContext->imageMemoryBarriers};

        VulkanWrapper().vkCmdPipelineBarrier2(vkCommandBuffer, &dependencyInfo);

        backendContext->scheduledTensorBarrierCount = 0;
        backendContext->scheduledImageBarrierCount  = 0;
        backendContext->scheduledBufferBarrierCount = 0;
    }
}

// Multiplies two VkDeviceSize values with overflow checking; returns false on overflow.
static bool checkedMulDeviceSize(VkDeviceSize a, VkDeviceSize b, VkDeviceSize& out)
{
    if (a == 0 || b == 0)
    {
        out = 0;
        return true;
    }
    if (a > (std::numeric_limits<VkDeviceSize>::max)() / b)
    {
        return false;
    }
    out = a * b;
    return true;
}

// Rounds value up to the next multiple of positive alignment (not limited to powers of two).
// Returns false if alignment is zero or the rounded result overflows VkDeviceSize.
static bool alignUpDeviceSize(VkDeviceSize value, VkDeviceSize alignment, VkDeviceSize& out)
{
    if (alignment == 0)
    {
        return false;
    }
    const VkDeviceSize remainder = value % alignment;
    if (remainder == 0)
    {
        out = value;
        return true;
    }
    const VkDeviceSize padding = alignment - remainder;
    if (value > (std::numeric_limits<VkDeviceSize>::max)() - padding)
    {
        return false;
    }
    out = value + padding;
    return true;
}

// Computes the least common multiple of two positive VkDeviceSize values with overflow checking.
static bool checkedLcmDeviceSize(VkDeviceSize a, VkDeviceSize b, VkDeviceSize& out)
{
    if (a == 0 || b == 0)
    {
        return false;
    }
    const VkDeviceSize divisor = std::gcd(a, b);
    return checkedMulDeviceSize(a / divisor, b, out);
}

// Computes the dynamic UBO ring-buffer capacity across all contexts, passes, and queued frames,
// budgeting for both large single CBs and multi-CB per-dispatch alignment.
static bool computeDynamicUniformBufferSize(uint32_t maxEffectContexts, VkDeviceSize strideAlignment, VkDeviceSize& outBufferSize)
{
    if (maxEffectContexts == 0 || strideAlignment == 0)
    {
        return false;
    }

    VkDeviceSize alignedBufferSize = 0;
    if (!alignUpDeviceSize(FFX_BUFFER_SIZE, strideAlignment, alignedBufferSize))
    {
        return false;
    }

    VkDeviceSize singleCbBudget = 0;
    if (!alignUpDeviceSize(FFX_MAX_CONST_SIZE, strideAlignment, singleCbBudget))
    {
        return false;
    }

    VkDeviceSize multiCbBudget = 0;
    if (!checkedMulDeviceSize(static_cast<VkDeviceSize>(FFX_MAX_NUM_CONST_BUFFERS), singleCbBudget, multiCbBudget))
    {
        return false;
    }

    const VkDeviceSize perDispatchBudget = (std::max)(alignedBufferSize, multiCbBudget);
    VkDeviceSize       totalDispatches   = static_cast<VkDeviceSize>(maxEffectContexts);
    const VkDeviceSize multipliers[]     = {
        static_cast<VkDeviceSize>(FFX_MAX_PASS_COUNT),
        static_cast<VkDeviceSize>(FFX_MAX_QUEUED_FRAMES),
    };
    for (VkDeviceSize factor : multipliers)
    {
        if (!checkedMulDeviceSize(totalDispatches, factor, totalDispatches))
        {
            return false;
        }
    }

    return checkedMulDeviceSize(perDispatchBudget, totalDispatches, outBufferSize);
}

// Unmaps and destroys the backend dynamic uniform buffer and backing memory, then resets UBO state.
static void destroyDynamicUniformBufferVK(BackendContext_VK* backendContext)
{
    if (!backendContext)
    {
        return;
    }

    if (backendContext->device != VK_NULL_HANDLE)
    {
        if (backendContext->uniformBufferMem != nullptr && backendContext->uniformBufferMemory != VK_NULL_HANDLE)
        {
            VulkanWrapper().vkUnmapMemory(backendContext->device, backendContext->uniformBufferMemory);
        }
        if (backendContext->uniformBuffer != VK_NULL_HANDLE)
        {
            VulkanWrapper().vkDestroyBuffer(backendContext->device, backendContext->uniformBuffer, VK_NULL_HANDLE);
        }
        if (backendContext->uniformBufferMemory != VK_NULL_HANDLE)
        {
            VulkanWrapper().vkFreeMemory(backendContext->device, backendContext->uniformBufferMemory, VK_NULL_HANDLE);
        }
    }

    backendContext->uniformBufferMem                 = nullptr;
    backendContext->uniformBuffer                    = VK_NULL_HANDLE;
    backendContext->uniformBufferMemory              = VK_NULL_HANDLE;
    backendContext->uniformBufferMemoryProperties    = 0;
    backendContext->minUniformBufferOffsetAlignment  = 1;
    backendContext->uniformBufferAlignment           = 0;
    backendContext->uniformBufferNonCoherentAtomSize = 1;
    backendContext->uniformBufferMaxRange            = 0;
    backendContext->uniformBufferSize                = 0;
    backendContext->uniformBufferAllocationSize      = 0;
    backendContext->uniformBufferOffset              = 0;
}

// Creates, binds, and persistently maps the dynamic uniform buffer with sub-allocation alignment
// honoring minUniformBufferOffsetAlignment (and nonCoherentAtomSize for non-coherent memory).
static FfxErrorCode createDynamicUniformBufferVK(BackendContext_VK* backendContext)
{
    FFX_ASSERT(backendContext != nullptr);

    VkPhysicalDeviceProperties physicalDeviceProperties = {};
    VulkanWrapper().vkGetPhysicalDeviceProperties(backendContext->physicalDevice, &physicalDeviceProperties);

    backendContext->gpuVendorId = static_cast<FfxGpuVendorId>(physicalDeviceProperties.vendorID);

    const VkDeviceSize minUboOffsetAlignment = (std::max)(physicalDeviceProperties.limits.minUniformBufferOffsetAlignment, VkDeviceSize{1});
    const VkDeviceSize nonCoherentAtomSize   = (std::max)(physicalDeviceProperties.limits.nonCoherentAtomSize, VkDeviceSize{1});

    backendContext->minUniformBufferOffsetAlignment  = minUboOffsetAlignment;
    backendContext->uniformBufferNonCoherentAtomSize = nonCoherentAtomSize;
    backendContext->uniformBufferMaxRange            = physicalDeviceProperties.limits.maxUniformBufferRange;

    VkDeviceSize strideAlignment = minUboOffsetAlignment;
    if (!computeDynamicUniformBufferSize(backendContext->maxEffectContexts, strideAlignment, backendContext->uniformBufferSize))
    {
        destroyDynamicUniformBufferVK(backendContext);
        return ffxLogError(FFX_ERROR_OUT_OF_MEMORY, "uniform buffer size calculation overflowed");
    }

    VkBufferCreateInfo bufferInfo = {};
    bufferInfo.sType              = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size               = backendContext->uniformBufferSize;
    bufferInfo.usage              = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufferInfo.sharingMode        = VK_SHARING_MODE_EXCLUSIVE;

    if (VulkanWrapper().vkCreateBuffer(backendContext->device, &bufferInfo, nullptr, &backendContext->uniformBuffer) != VK_SUCCESS)
    {
        destroyDynamicUniformBufferVK(backendContext);
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateBuffer failed for the uniform buffer");
    }

    const auto selectUniformBufferMemory = [&](const VkMemoryRequirements& reqs, uint32_t& outTypeIndex, VkMemoryPropertyFlags& outProps) -> bool {
        outTypeIndex = findMemoryTypeIndex(backendContext, reqs, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, outProps);
        if (outTypeIndex == UINT32_MAX)
        {
            outTypeIndex = findMemoryTypeIndex(backendContext, reqs, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, outProps);
        }
        return outTypeIndex != UINT32_MAX;
    };

    VkMemoryRequirements memRequirements = {};
    VulkanWrapper().vkGetBufferMemoryRequirements(backendContext->device, backendContext->uniformBuffer, &memRequirements);

    uint32_t memoryTypeIndex = UINT32_MAX;
    if (!selectUniformBufferMemory(memRequirements, memoryTypeIndex, backendContext->uniformBufferMemoryProperties))
    {
        destroyDynamicUniformBufferVK(backendContext);
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "failed to find a compatible memory type for the uniform buffer");
    }

    // Non-coherent allocations cannot share a flush atom between adjacent sub-allocations.
    if ((backendContext->uniformBufferMemoryProperties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0)
    {
        VkDeviceSize nonCoherentStride = 0;
        if (!checkedLcmDeviceSize(minUboOffsetAlignment, nonCoherentAtomSize, nonCoherentStride))
        {
            destroyDynamicUniformBufferVK(backendContext);
            return ffxLogError(FFX_ERROR_OUT_OF_MEMORY, "uniform buffer alignment calculation overflowed");
        }

        if (nonCoherentStride != strideAlignment)
        {
            strideAlignment                = nonCoherentStride;
            VkDeviceSize resizedBufferSize = 0;
            if (!computeDynamicUniformBufferSize(backendContext->maxEffectContexts, strideAlignment, resizedBufferSize))
            {
                destroyDynamicUniformBufferVK(backendContext);
                return ffxLogError(FFX_ERROR_OUT_OF_MEMORY, "uniform buffer size calculation overflowed");
            }

            VulkanWrapper().vkDestroyBuffer(backendContext->device, backendContext->uniformBuffer, nullptr);
            backendContext->uniformBuffer     = VK_NULL_HANDLE;
            backendContext->uniformBufferSize = resizedBufferSize;

            bufferInfo.size = backendContext->uniformBufferSize;
            if (VulkanWrapper().vkCreateBuffer(backendContext->device, &bufferInfo, nullptr, &backendContext->uniformBuffer) != VK_SUCCESS)
            {
                destroyDynamicUniformBufferVK(backendContext);
                return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateBuffer failed for the uniform buffer");
            }

            memRequirements = {};
            VulkanWrapper().vkGetBufferMemoryRequirements(backendContext->device, backendContext->uniformBuffer, &memRequirements);
            if (!selectUniformBufferMemory(memRequirements, memoryTypeIndex, backendContext->uniformBufferMemoryProperties))
            {
                destroyDynamicUniformBufferVK(backendContext);
                return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "failed to find a compatible memory type for the uniform buffer");
            }
        }
    }

    backendContext->uniformBufferAlignment = strideAlignment;

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize  = memRequirements.size;
    allocInfo.memoryTypeIndex = memoryTypeIndex;

    const VkResult allocResult = VulkanWrapper().vkAllocateMemory(backendContext->device, &allocInfo, nullptr, &backendContext->uniformBufferMemory);
    if (allocResult != VK_SUCCESS)
    {
        destroyDynamicUniformBufferVK(backendContext);
        switch (allocResult)
        {
        case VK_ERROR_OUT_OF_HOST_MEMORY:
        case VK_ERROR_OUT_OF_DEVICE_MEMORY:
            return ffxLogError(FFX_ERROR_OUT_OF_MEMORY, "vkAllocateMemory ran out of host or device memory for the uniform buffer");
        default:
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkAllocateMemory returned an unexpected error for the uniform buffer");
        }
    }
    backendContext->uniformBufferAllocationSize = allocInfo.allocationSize;

    if (VulkanWrapper().vkBindBufferMemory(backendContext->device, backendContext->uniformBuffer, backendContext->uniformBufferMemory, 0) != VK_SUCCESS)
    {
        destroyDynamicUniformBufferVK(backendContext);
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkBindBufferMemory failed for the uniform buffer");
    }

    // Map the entire allocation so atom-aligned tail flushes stay within the mapped range.
    if (VulkanWrapper().vkMapMemory(backendContext->device, backendContext->uniformBufferMemory, 0, VK_WHOLE_SIZE, 0, &backendContext->uniformBufferMem) !=
        VK_SUCCESS)
    {
        destroyDynamicUniformBufferVK(backendContext);
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkMapMemory failed for the uniform buffer");
    }

    backendContext->uniformBufferOffset = 0;
    return FFX_OK;
}

FfxConstantAllocation BackendContext_VK::FallbackConstantAllocator(void* data, FfxUInt64 dataSize, FfxErrorCode* outError)
{
    FfxConstantAllocation       allocation{};
    std::lock_guard<std::mutex> cbLock{uniformBufferMutex};

    const auto setError = [&](FfxErrorCode code) {
        if (outError != nullptr)
        {
            *outError = code;
        }
    };
    setError(FFX_OK);

    if (data == nullptr || dataSize == 0)
    {
        setError(FFX_ERROR_INVALID_ARGUMENT);
        return allocation;
    }

    if (uniformBufferMem == nullptr || uniformBuffer == VK_NULL_HANDLE || uniformBufferAlignment == 0)
    {
        setError(FFX_ERROR_INSUFFICIENT_MEMORY);
        return allocation;
    }

    const VkDeviceSize requestedSize = static_cast<VkDeviceSize>(dataSize);
    if (requestedSize > uniformBufferSize)
    {
        setError(FFX_ERROR_INSUFFICIENT_MEMORY);
        return allocation;
    }
    if (uniformBufferMaxRange > 0 && requestedSize > uniformBufferMaxRange)
    {
        setError(FFX_ERROR_INVALID_ARGUMENT);
        return allocation;
    }

    VkDeviceSize alignedDataSize = 0;
    if (!alignUpDeviceSize(requestedSize, uniformBufferAlignment, alignedDataSize) || alignedDataSize > uniformBufferSize)
    {
        setError(FFX_ERROR_INSUFFICIENT_MEMORY);
        return allocation;
    }

    if (uniformBufferOffset > uniformBufferSize || alignedDataSize > uniformBufferSize - uniformBufferOffset)
    {
        uniformBufferOffset = 0;
    }

    const VkDeviceSize writeOffset = uniformBufferOffset;
    void*              pBuffer     = static_cast<uint8_t*>(uniformBufferMem) + writeOffset;
    memcpy(pBuffer, data, static_cast<size_t>(requestedSize));

    if ((uniformBufferMemoryProperties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0)
    {
        const VkDeviceSize atomSize    = (std::max)(uniformBufferNonCoherentAtomSize, VkDeviceSize{1});
        const VkDeviceSize flushOffset = (writeOffset / atomSize) * atomSize;
        const VkDeviceSize writeEnd    = writeOffset + requestedSize;

        VkDeviceSize flushEnd = 0;
        if (!alignUpDeviceSize(writeEnd, atomSize, flushEnd))
        {
            if (uniformBufferAllocationSize == 0)
            {
                setError(FFX_ERROR_BACKEND_API_ERROR);
                return allocation;
            }
            flushEnd = uniformBufferAllocationSize;
        }
        else if (uniformBufferAllocationSize > 0 && flushEnd > uniformBufferAllocationSize)
        {
            flushEnd = uniformBufferAllocationSize;
        }

        if (flushEnd <= flushOffset)
        {
            setError(FFX_ERROR_BACKEND_API_ERROR);
            return allocation;
        }

        VkMappedMemoryRange memoryRange = {};
        memoryRange.sType               = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        memoryRange.memory              = uniformBufferMemory;
        memoryRange.offset              = flushOffset;
        memoryRange.size                = flushEnd - flushOffset;

        if (VulkanWrapper().vkFlushMappedMemoryRanges(device, 1, &memoryRange) != VK_SUCCESS)
        {
            setError(FFX_ERROR_BACKEND_API_ERROR);
            return allocation;
        }
    }

    if (alignedDataSize >= uniformBufferSize - writeOffset)
    {
        uniformBufferOffset = 0;
    }
    else
    {
        uniformBufferOffset = writeOffset + alignedDataSize;
    }

    allocation.resource.resource = uniformBuffer;
    allocation.handle            = static_cast<FfxUInt64>(writeOffset);
    return allocation;
}

void resetBackendContext(BackendContext_VK* backendContext)
{
    // Reset the context while preserving maxEffectContexts and any registered custom allocator.
    uint32_t                   maxEffectContexts   = backendContext->maxEffectContexts;
    FfxConstantBufferAllocator fpConstantAllocator = backendContext->fpConstantAllocator;

    reinitializeBackendContextMemoryVK(backendContext);

    backendContext->maxEffectContexts   = maxEffectContexts;
    backendContext->fpConstantAllocator = fpConstantAllocator;
}

//////////////////////////////////////////////////////////////////////////
// VK back end implementation

FfxErrorCode SetupMessageCallback(FfxInterface* backendInterface, FfxLogMessageCallback ffxMessageCallback)
{
    FFX_ASSERT(NULL != backendInterface);

    backendInterface->fpMessage = ffxMessageCallback;

    return FFX_OK;
}

FfxVersionNumber GetSDKVersionVK(FfxInterface* backendInterface)
{
    return FFX_SDK_MAKE_VERSION(FFX_SDK_VERSION_MAJOR, FFX_SDK_VERSION_MINOR, FFX_SDK_VERSION_PATCH);
}

FfxErrorCode GetEffectGpuMemoryUsageVK(FfxInterface* backendInterface, FfxUInt32 effectContextId, FfxEffectMemoryUsage* outVramUsage)
{
    FFX_ASSERT(NULL != backendInterface);
    FFX_ASSERT(NULL != outVramUsage);

    BackendContext_VK*                backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    BackendContext_VK::EffectContext& effectContext  = backendContext->pEffectContexts[effectContextId];

    *outVramUsage = effectContext.vramUsage;

    return FFX_OK;
}

FfxErrorCode GetBackendGpuMemoryUsageVK(FfxInterface* backendInterface, FfxEffectMemoryUsage* outVramUsage)
{
    FFX_ASSERT(NULL != backendInterface);
    FFX_ASSERT(NULL != outVramUsage);

    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    *outVramUsage                    = {};
    outVramUsage->totalUsageInBytes  = backendContext->uniformBufferAllocationSize;
    outVramUsage->bufferUsageInBytes = backendContext->uniformBufferAllocationSize;

    return FFX_OK;
}

class VkFuncLoader
{
public:
    explicit VkFuncLoader(VkDeviceContext* vkDeviceContext)
        : getInstanceProcAddrPtr(vkDeviceContext->vkGetInstanceProcAddr)
        , getDeviceProcAddrPtr(vkDeviceContext->vkDeviceProcAddr)
        , device(vkDeviceContext->vkDevice)
        , instance(vkDeviceContext->vkInstance)
    {
        FFX_ASSERT(NULL != getInstanceProcAddrPtr);
        FFX_ASSERT(NULL != getDeviceProcAddrPtr);
        FFX_ASSERT(VK_NULL_HANDLE != device);
        FFX_ASSERT(VK_NULL_HANDLE != instance);
    }

    template <typename T>
    bool getDeviceProc(T& funcPtr, const char* name)
    {
        return getProcInternal(funcPtr, name, getDeviceProcAddrPtr, device);
    }

    template <typename T>
    bool getInstanceProc(T& funcPtr, const char* name)
    {
        return getProcInternal(funcPtr, name, getInstanceProcAddrPtr, instance);
    }

private:
    template <typename T, typename FuncType, typename HandleType>
    bool getProcInternal(T& funcPtr, const char* name, const FuncType& getProcAddrPtr, HandleType handle)
    {
        FFX_ASSERT(NULL != getProcAddrPtr);

        funcPtr = reinterpret_cast<T>(getProcAddrPtr(handle, name));

        if (!funcPtr)
        {
            // Try to load the khr version function if the function is not available
            char aliasNameKHR[128];
            snprintf(aliasNameKHR, sizeof(aliasNameKHR), "%sKHR", name);
            funcPtr = reinterpret_cast<T>(getProcAddrPtr(handle, aliasNameKHR));
        }

        if (!funcPtr)
        {
            // Try to load the ext version function if the function is not available
            char aliasNameEXT[128];
            snprintf(aliasNameEXT, sizeof(aliasNameEXT), "%sEXT", name);
            funcPtr = reinterpret_cast<T>(getProcAddrPtr(handle, aliasNameEXT));
        }

        return funcPtr != nullptr;
    }

    PFN_vkGetInstanceProcAddr getInstanceProcAddrPtr;
    PFN_vkGetDeviceProcAddr   getDeviceProcAddrPtr;
    VkInstance                instance = VK_NULL_HANDLE;
    VkDevice                  device   = VK_NULL_HANDLE;
};

FfxErrorCode CreateBackendContextVK(FfxInterface* backendInterface, FfxEffect effect, FfxEffectBindlessConfig* bindlessConfig, FfxUInt32* effectContextId)
{
    VkDeviceContext* vkDeviceContext = reinterpret_cast<VkDeviceContext*>(backendInterface->device);

    FFX_ASSERT(NULL != backendInterface);
    FFX_ASSERT(NULL != vkDeviceContext);
    FFX_ASSERT(VK_NULL_HANDLE != vkDeviceContext->vkDevice);
    FFX_ASSERT(VK_NULL_HANDLE != vkDeviceContext->vkPhysicalDevice);

    // set up some internal resources we need (space for resource views and constant buffers)
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    if (bindlessConfig)
    {
        const uint64_t bindlessPoolStart     = static_cast<uint64_t>(backendContext->maxEffectContexts) * FFX_MAX_QUEUED_FRAMES * FFX_MAX_RESOURCE_COUNT * 2;
        const uint64_t bindlessPoolEnd       = bindlessPoolStart + FFX_MAX_BINDLESS_DESCRIPTOR_COUNT;
        const uint64_t effectiveBindlessBase = backendContext->refCount ? static_cast<uint64_t>(backendContext->bindlessBase) : bindlessPoolStart;
        const uint64_t requiredBindlessViews = static_cast<uint64_t>(bindlessConfig->maxTextureSrvs) + static_cast<uint64_t>(bindlessConfig->maxTextureUavs);
        if (effectiveBindlessBase > bindlessPoolEnd || requiredBindlessViews > bindlessPoolEnd - effectiveBindlessBase)
        {
            return ffxLogError(FFX_ERROR_INSUFFICIENT_MEMORY, "bindless texture resource views exceed FFX_MAX_BINDLESS_DESCRIPTOR_COUNT");
        }
    }

    // Set things up if this is the first invocation
    if (!backendContext->refCount)
    {
        resetBackendContext(backendContext);

        // Map all of our pointers
        uint32_t gpuJobDescArraySize = FFX_ALIGN_UP(backendContext->maxEffectContexts * FFX_MAX_GPU_JOBS * sizeof(FfxGpuJobDescription), sizeof(uint32_t));
        uint32_t resourceViewArraySize =
            FFX_ALIGN_UP(((backendContext->maxEffectContexts * FFX_MAX_QUEUED_FRAMES * FFX_MAX_RESOURCE_COUNT * 2) + FFX_MAX_BINDLESS_DESCRIPTOR_COUNT) *
                             sizeof(BackendContext_VK::VkResourceView),
                         sizeof(uint32_t));
        uint32_t stagingRingBufferArraySize = FFX_ALIGN_UP(backendContext->maxEffectContexts * FFX_CONSTANT_BUFFER_RING_BUFFER_SIZE, sizeof(uint32_t));
        uint32_t pipelineArraySize =
            FFX_ALIGN_UP(backendContext->maxEffectContexts * FFX_MAX_PASS_COUNT * sizeof(BackendContext_VK::PipelineLayout), sizeof(uint32_t));
        uint32_t resourceArraySize =
            FFX_ALIGN_UP(backendContext->maxEffectContexts * FFX_MAX_RESOURCE_COUNT * sizeof(BackendContext_VK::Resource), sizeof(uint32_t));
        uint32_t contextArraySize = FFX_ALIGN_UP(backendContext->maxEffectContexts * sizeof(BackendContext_VK::EffectContext), sizeof(uint32_t));
        uint8_t* pMem             = (uint8_t*)((BackendContext_VK*)(backendContext + 1));

        // Map gpu job array
        backendContext->pGpuJobs = (FfxGpuJobDescription*)pMem;
        memset(backendContext->pGpuJobs, 0, gpuJobDescArraySize);
        pMem += gpuJobDescArraySize;

        // Map the resource view array
        backendContext->pResourceViews = (BackendContext_VK::VkResourceView*)(pMem);
        memset(backendContext->pResourceViews, 0, resourceViewArraySize);
        pMem += resourceViewArraySize;

        // Map the staging ring buffer array
        backendContext->pStagingRingBuffer = (uint8_t*)pMem;
        memset(backendContext->pStagingRingBuffer, 0, stagingRingBufferArraySize);
        pMem += stagingRingBufferArraySize;

        // Map pipeline array
        backendContext->pPipelineLayouts = (BackendContext_VK::PipelineLayout*)pMem;
        memset(backendContext->pPipelineLayouts, 0, pipelineArraySize);
        pMem += pipelineArraySize;

        // Map resource array
        backendContext->pResources = (BackendContext_VK::Resource*)pMem;
        memset(backendContext->pResources, 0, resourceArraySize);
        pMem += resourceArraySize;

        // Clear out all resource mappings
        for (uint32_t i = 0; i < backendContext->maxEffectContexts * FFX_MAX_RESOURCE_COUNT; ++i)
        {
            backendContext->pResources[i].uavViewIndex    = -1;
            backendContext->pResources[i].srvViewIndex    = -1;
            backendContext->pResources[i].tensorViewIndex = -1;
        }

        // Map context array — align pMem to EffectContext's required alignment before assigning
        pMem                            = (uint8_t*)FFX_ALIGN_UP((uintptr_t)pMem, alignof(BackendContext_VK::EffectContext));
        backendContext->pEffectContexts = (BackendContext_VK::EffectContext*)pMem;
        memset(backendContext->pEffectContexts, 0, contextArraySize);
        pMem += contextArraySize;

        // Map extension array
        backendContext->extensionProperties = (VkExtensionProperties*)pMem;

        FFX_ASSERT(vkDeviceContext->vkDeviceProcAddr != NULL);

        if (vkDeviceContext->vkInstance != VK_NULL_HANDLE)
        {
            backendContext->instance = vkDeviceContext->vkInstance;
        }

        if (vkDeviceContext->vkDevice != VK_NULL_HANDLE)
        {
            backendContext->device = vkDeviceContext->vkDevice;
        }

        if (vkDeviceContext->vkPhysicalDevice != VK_NULL_HANDLE)
        {
            backendContext->physicalDevice = vkDeviceContext->vkPhysicalDevice;
        }

        // enumerate all the device extensions
        backendContext->numDeviceExtensions = 0;
        VulkanWrapper().vkEnumerateDeviceExtensionProperties(backendContext->physicalDevice, nullptr, &backendContext->numDeviceExtensions, nullptr);
        VulkanWrapper().vkEnumerateDeviceExtensionProperties(
            backendContext->physicalDevice, nullptr, &backendContext->numDeviceExtensions, backendContext->extensionProperties);

        // Initialize the device capabilities
        GetDeviceCapabilitiesVK(backendInterface, &backendInterface->deviceCapabilities);

        constexpr std::array<VkFormat, 2> packed10Formats = {VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_FORMAT_A2B10G10R10_UNORM_PACK32};
        for (size_t index = 0; index < packed10Formats.size(); ++index)
            VulkanWrapper().vkGetPhysicalDeviceFormatProperties(
                backendContext->physicalDevice, packed10Formats[index], &backendContext->packed10FormatProperties[index]);

        // create a global descriptor pool to hold all descriptors we'll need
        VkDescriptorPoolCreateInfo descriptorPoolCreateInfo = {};
        VkDescriptorPoolSize       poolSizes[]              = {
            {VK_DESCRIPTOR_TYPE_SAMPLER,
             backendContext->maxEffectContexts * FFX_MAX_RESOURCE_COUNT * FFX_MAX_PASS_COUNT * FFX_MAX_QUEUED_FRAMES * MAX_PIPELINE_USAGE_PER_FRAME},
            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
             backendContext->maxEffectContexts * FFX_MAX_RESOURCE_COUNT * FFX_MAX_PASS_COUNT * FFX_MAX_QUEUED_FRAMES * MAX_PIPELINE_USAGE_PER_FRAME},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
             backendContext->maxEffectContexts * FFX_MAX_RESOURCE_COUNT * FFX_MAX_PASS_COUNT * FFX_MAX_QUEUED_FRAMES * MAX_PIPELINE_USAGE_PER_FRAME},
            {VK_DESCRIPTOR_TYPE_SAMPLER,
             backendContext->maxEffectContexts * FFX_MAX_RESOURCE_COUNT * FFX_MAX_PASS_COUNT * FFX_MAX_QUEUED_FRAMES * MAX_PIPELINE_USAGE_PER_FRAME},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
             backendContext->maxEffectContexts * FFX_MAX_RESOURCE_COUNT * FFX_MAX_PASS_COUNT * FFX_MAX_QUEUED_FRAMES * MAX_PIPELINE_USAGE_PER_FRAME},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
             backendContext->maxEffectContexts * FFX_MAX_RESOURCE_COUNT * FFX_MAX_PASS_COUNT * FFX_MAX_QUEUED_FRAMES * MAX_PIPELINE_USAGE_PER_FRAME},
            {VK_DESCRIPTOR_TYPE_TENSOR_ARM,
             backendContext->maxEffectContexts * FFX_MAX_RESOURCE_COUNT * FFX_MAX_PASS_COUNT * FFX_MAX_QUEUED_FRAMES * MAX_PIPELINE_USAGE_PER_FRAME},
        };

        descriptorPoolCreateInfo.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        descriptorPoolCreateInfo.pNext         = nullptr;
        descriptorPoolCreateInfo.flags         = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        descriptorPoolCreateInfo.poolSizeCount = 7;
        descriptorPoolCreateInfo.pPoolSizes    = poolSizes;
        descriptorPoolCreateInfo.maxSets       = backendContext->maxEffectContexts * FFX_MAX_PASS_COUNT * MAX_PIPELINE_USAGE_PER_FRAME * FFX_MAX_QUEUED_FRAMES;

        if (VulkanWrapper().vkCreateDescriptorPool(backendContext->device, &descriptorPoolCreateInfo, nullptr, &backendContext->descriptorPool) != VK_SUCCESS)
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateDescriptorPool failed");
        }

        // set bindless resource view to base
        backendContext->bindlessBase = (backendContext->maxEffectContexts * FFX_MAX_QUEUED_FRAMES * FFX_MAX_RESOURCE_COUNT * 2);

        const FfxErrorCode uboResult = createDynamicUniformBufferVK(backendContext);
        if (uboResult != FFX_OK)
        {
            if (backendContext->descriptorPool != VK_NULL_HANDLE)
            {
                VulkanWrapper().vkDestroyDescriptorPool(backendContext->device, backendContext->descriptorPool, nullptr);
                backendContext->descriptorPool = VK_NULL_HANDLE;
            }
            backendContext->device         = VK_NULL_HANDLE;
            backendContext->physicalDevice = VK_NULL_HANDLE;
            resetBackendContext(backendContext);
            return uboResult;
        }
    }

    // Increment the ref count
    ++backendContext->refCount;

    // Get an available context id
    for (uint32_t i = 0; i < backendContext->maxEffectContexts; ++i)
    {
        if (!backendContext->pEffectContexts[i].active)
        {
            *effectContextId = i;

            // Reset everything accordingly
            BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[i];
            effectContext.active                            = true;
            effectContext.effectId                          = effect;

            effectContext.nextStaticResource     = (i * FFX_MAX_RESOURCE_COUNT) + 1;
            effectContext.nextDynamicResource    = getDynamicResourcesStartIndex(i);
            effectContext.nextStaticResourceView = (i * FFX_MAX_QUEUED_FRAMES * FFX_MAX_RESOURCE_COUNT * 2);
            for (uint32_t frameIndex = 0; frameIndex < FFX_MAX_QUEUED_FRAMES; ++frameIndex)
            {
                effectContext.nextDynamicResourceView[frameIndex] = getDynamicResourceViewsStartIndex(i, frameIndex);
            }
            effectContext.nextPipelineLayout = (i * FFX_MAX_PASS_COUNT);
            effectContext.frameIndex         = 0;

            if (bindlessConfig)
            {
                effectContext.bindlessTextureSrvHeapStart = backendContext->bindlessBase;
                effectContext.bindlessTextureSrvHeapSize  = bindlessConfig->maxTextureSrvs;

                backendContext->bindlessBase += bindlessConfig->maxTextureSrvs;

                effectContext.bindlessBufferSrvHeapSize = bindlessConfig->maxBufferSrvs;

                effectContext.bindlessTextureUavHeapStart = backendContext->bindlessBase;
                effectContext.bindlessTextureUavHeapSize  = bindlessConfig->maxTextureUavs;

                backendContext->bindlessBase += bindlessConfig->maxTextureUavs;

                effectContext.bindlessBufferUavHeapSize = bindlessConfig->maxBufferUavs;

                // create a bindless descriptor pool local to the current effect
                VkDescriptorPoolCreateInfo descriptorPoolCreateInfo = {};
                VkDescriptorPoolSize       poolSizes[3];

                uint32_t poolSizeCount = 0;

                if (bindlessConfig->maxTextureSrvs > 0)
                {
                    VkDescriptorPoolSize& poolSize = poolSizes[poolSizeCount++];

                    poolSize.type            = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                    poolSize.descriptorCount = bindlessConfig->maxTextureSrvs;
                }

                if (bindlessConfig->maxTextureUavs > 0)
                {
                    VkDescriptorPoolSize& poolSize = poolSizes[poolSizeCount++];

                    poolSize.type            = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                    poolSize.descriptorCount = bindlessConfig->maxTextureUavs;
                }

                if (bindlessConfig->maxBufferSrvs > 0 || bindlessConfig->maxBufferUavs > 0)
                {
                    VkDescriptorPoolSize& poolSize = poolSizes[poolSizeCount++];

                    poolSize.type            = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    poolSize.descriptorCount = bindlessConfig->maxBufferSrvs + bindlessConfig->maxBufferUavs;
                }

                descriptorPoolCreateInfo.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
                descriptorPoolCreateInfo.pNext         = nullptr;
                descriptorPoolCreateInfo.flags         = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
                descriptorPoolCreateInfo.poolSizeCount = poolSizeCount;
                descriptorPoolCreateInfo.pPoolSizes    = poolSizes;
                descriptorPoolCreateInfo.maxSets       = poolSizeCount;

                if (VulkanWrapper().vkCreateDescriptorPool(backendContext->device, &descriptorPoolCreateInfo, nullptr, &effectContext.bindlessDescriptorPool) !=
                    VK_SUCCESS)
                {
                    return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateDescriptorPool failed for bindless resources");
                }

                // create the descriptor layout for bindless texture srv buffers
                if (bindlessConfig->maxTextureSrvs > 0)
                {
                    VkDescriptorSetLayoutBinding binding = {
                        0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, bindlessConfig->maxTextureSrvs, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

                    VkDescriptorBindingFlags bindingFlags[] = {VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT};

                    VkDescriptorSetLayoutBindingFlagsCreateInfo setLayoutBindingFlags = {};

                    setLayoutBindingFlags.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
                    setLayoutBindingFlags.bindingCount  = 1;
                    setLayoutBindingFlags.pBindingFlags = bindingFlags;

                    VkDescriptorSetLayoutCreateInfo layoutInfo = {};
                    layoutInfo.sType                           = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
                    layoutInfo.pNext                           = &setLayoutBindingFlags;
                    layoutInfo.bindingCount                    = 1;
                    layoutInfo.pBindings                       = &binding;

                    if (VulkanWrapper().vkCreateDescriptorSetLayout(
                            backendContext->device, &layoutInfo, nullptr, &effectContext.bindlessTextureSrvDescriptorSetLayout) != VK_SUCCESS)
                    {
                        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateDescriptorSetLayout failed for the bindless texture SRV");
                    }

                    // allocate descriptor set
                    VkDescriptorSetAllocateInfo setAllocateInfo = {};
                    setAllocateInfo.sType                       = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
                    setAllocateInfo.descriptorPool              = effectContext.bindlessDescriptorPool;
                    setAllocateInfo.descriptorSetCount          = 1;
                    setAllocateInfo.pSetLayouts                 = &effectContext.bindlessTextureSrvDescriptorSetLayout;

                    VulkanWrapper().vkAllocateDescriptorSets(backendContext->device, &setAllocateInfo, &effectContext.bindlessTextureSrvDescriptorSet);
                }

                // create the descriptor layout for bindless buffer srv buffers
                if (bindlessConfig->maxBufferSrvs > 0)
                {
                    VkDescriptorSetLayoutBinding binding = {
                        0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, bindlessConfig->maxBufferSrvs, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

                    VkDescriptorBindingFlags bindingFlags[] = {VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT};

                    VkDescriptorSetLayoutBindingFlagsCreateInfo setLayoutBindingFlags = {};

                    setLayoutBindingFlags.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
                    setLayoutBindingFlags.bindingCount  = 1;
                    setLayoutBindingFlags.pBindingFlags = bindingFlags;

                    VkDescriptorSetLayoutCreateInfo layoutInfo = {};
                    layoutInfo.sType                           = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
                    layoutInfo.pNext                           = &setLayoutBindingFlags;
                    layoutInfo.bindingCount                    = 1;
                    layoutInfo.pBindings                       = &binding;

                    if (VulkanWrapper().vkCreateDescriptorSetLayout(
                            backendContext->device, &layoutInfo, nullptr, &effectContext.bindlessBufferSrvDescriptorSetLayout) != VK_SUCCESS)
                    {
                        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateDescriptorSetLayout failed for the bindless buffer SRV");
                    }

                    // allocate descriptor set
                    VkDescriptorSetAllocateInfo setAllocateInfo = {};
                    setAllocateInfo.sType                       = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
                    setAllocateInfo.descriptorPool              = effectContext.bindlessDescriptorPool;
                    setAllocateInfo.descriptorSetCount          = 1;
                    setAllocateInfo.pSetLayouts                 = &effectContext.bindlessBufferSrvDescriptorSetLayout;

                    VulkanWrapper().vkAllocateDescriptorSets(backendContext->device, &setAllocateInfo, &effectContext.bindlessBufferSrvDescriptorSet);
                }

                // create the descriptor layout for bindless texture uav buffers
                if (bindlessConfig->maxTextureUavs > 0)
                {
                    VkDescriptorSetLayoutBinding binding = {
                        0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, bindlessConfig->maxTextureUavs, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

                    VkDescriptorBindingFlags bindingFlags[] = {VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT};

                    VkDescriptorSetLayoutBindingFlagsCreateInfo setLayoutBindingFlags = {};

                    setLayoutBindingFlags.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
                    setLayoutBindingFlags.bindingCount  = 1;
                    setLayoutBindingFlags.pBindingFlags = bindingFlags;

                    VkDescriptorSetLayoutCreateInfo layoutInfo = {};
                    layoutInfo.sType                           = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
                    layoutInfo.pNext                           = &setLayoutBindingFlags;
                    layoutInfo.bindingCount                    = 1;
                    layoutInfo.pBindings                       = &binding;

                    if (VulkanWrapper().vkCreateDescriptorSetLayout(
                            backendContext->device, &layoutInfo, nullptr, &effectContext.bindlessTextureUavDescriptorSetLayout) != VK_SUCCESS)
                    {
                        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateDescriptorSetLayout failed for the bindless texture UAV");
                    }

                    // allocate descriptor set
                    VkDescriptorSetAllocateInfo setAllocateInfo = {};
                    setAllocateInfo.sType                       = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
                    setAllocateInfo.descriptorPool              = effectContext.bindlessDescriptorPool;
                    setAllocateInfo.descriptorSetCount          = 1;
                    setAllocateInfo.pSetLayouts                 = &effectContext.bindlessTextureUavDescriptorSetLayout;

                    VulkanWrapper().vkAllocateDescriptorSets(backendContext->device, &setAllocateInfo, &effectContext.bindlessTextureUavDescriptorSet);
                }

                // create the descriptor layout for bindless buffer uav buffers
                if (bindlessConfig->maxBufferUavs > 0)
                {
                    VkDescriptorSetLayoutBinding binding = {
                        0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, bindlessConfig->maxBufferUavs, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

                    VkDescriptorBindingFlags bindingFlags[] = {VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT};

                    VkDescriptorSetLayoutBindingFlagsCreateInfo setLayoutBindingFlags = {};

                    setLayoutBindingFlags.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
                    setLayoutBindingFlags.bindingCount  = 1;
                    setLayoutBindingFlags.pBindingFlags = bindingFlags;

                    VkDescriptorSetLayoutCreateInfo layoutInfo = {};
                    layoutInfo.sType                           = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
                    layoutInfo.pNext                           = &setLayoutBindingFlags;
                    layoutInfo.bindingCount                    = 1;
                    layoutInfo.pBindings                       = &binding;

                    if (VulkanWrapper().vkCreateDescriptorSetLayout(
                            backendContext->device, &layoutInfo, nullptr, &effectContext.bindlessBufferUavDescriptorSetLayout) != VK_SUCCESS)
                    {
                        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateDescriptorSetLayout failed for the bindless buffer UAV");
                    }

                    // allocate descriptor set
                    VkDescriptorSetAllocateInfo setAllocateInfo = {};
                    setAllocateInfo.sType                       = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
                    setAllocateInfo.descriptorPool              = effectContext.bindlessDescriptorPool;
                    setAllocateInfo.descriptorSetCount          = 1;
                    setAllocateInfo.pSetLayouts                 = &effectContext.bindlessBufferUavDescriptorSetLayout;

                    VulkanWrapper().vkAllocateDescriptorSets(backendContext->device, &setAllocateInfo, &effectContext.bindlessBufferUavDescriptorSet);
                }
            }
            else
            {
                effectContext.bindlessTextureSrvHeapStart = 0;
                effectContext.bindlessTextureSrvHeapSize  = 0;
                effectContext.bindlessBufferSrvHeapSize   = 0;
                effectContext.bindlessTextureUavHeapStart = 0;
                effectContext.bindlessTextureUavHeapSize  = 0;
                effectContext.bindlessBufferUavHeapSize   = 0;
            }

            break;
        }
    }

    return FFX_OK;
}

FfxErrorCode GetDeviceCapabilitiesVK(FfxInterface* backendInterface, FfxDeviceCapabilities* deviceCapabilities)
{
    FFX_ASSERT(backendInterface);
    FFX_ASSERT(deviceCapabilities);

    // Check if already initialized
    if (backendInterface->devCapInitialized)
    {
        if (deviceCapabilities != &backendInterface->deviceCapabilities)
        {
            memcpy(deviceCapabilities, &backendInterface->deviceCapabilities, sizeof(FfxDeviceCapabilities));
        }
        return FFX_OK;
    }

    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    FFX_ASSERT(backendContext);
    if (backendContext->physicalDevice == VK_NULL_HANDLE)
    {
        // In case the backend context is not created, early out
        return FFX_OK;
    }

    memset(deviceCapabilities, 0, sizeof(FfxDeviceCapabilities));
    // no shader model in vulkan so assume the minimum
    deviceCapabilities->maximumSupportedShaderModel = FFX_SHADER_MODEL_5_1;
    // We will get this from the query below, but we should be clear here we are expecting 16 lanes
    deviceCapabilities->waveLaneCountMin = 16;
    deviceCapabilities->waveLaneCountMax = 16;

    VkPhysicalDeviceProperties physicalDeviceProperties = {};
    VulkanWrapper().vkGetPhysicalDeviceProperties(backendContext->physicalDevice, &physicalDeviceProperties);

    VkPhysicalDeviceFeatures2 physicalDeviceFeatures = {};
    physicalDeviceFeatures.sType                     = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    VulkanWrapper().vkGetPhysicalDeviceFeatures2(backendContext->physicalDevice, &physicalDeviceFeatures);
    deviceCapabilities->fragmentStoresAndAtomicsSupported = physicalDeviceFeatures.features.fragmentStoresAndAtomics == VK_TRUE;

    VkFormatProperties r11g11b10FormatProperties = {};
    VulkanWrapper().vkGetPhysicalDeviceFormatProperties(backendContext->physicalDevice, VK_FORMAT_B10G11R11_UFLOAT_PACK32, &r11g11b10FormatProperties);
    deviceCapabilities->r11g11b10StorageImageSupported = physicalDeviceFeatures.features.shaderStorageImageExtendedFormats == VK_TRUE &&
                                                         (r11g11b10FormatProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;

    bool shaderFloat16Supported                      = false;
    bool storageBuffer16BitAccessSupported           = false;
    bool uniformAndStorageBuffer16BitAccessSupported = false;
    if (physicalDeviceProperties.apiVersion >= VK_API_VERSION_1_1)
    {
        VkPhysicalDeviceVulkan11Features vulkan11Features = {};
        vulkan11Features.sType                            = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;

        VkPhysicalDeviceFeatures2 physicalDeviceFeatures11 = {};
        physicalDeviceFeatures11.sType                     = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        physicalDeviceFeatures11.pNext                     = &vulkan11Features;
        VulkanWrapper().vkGetPhysicalDeviceFeatures2(backendContext->physicalDevice, &physicalDeviceFeatures11);

        storageBuffer16BitAccessSupported           = vulkan11Features.storageBuffer16BitAccess == VK_TRUE;
        uniformAndStorageBuffer16BitAccessSupported = vulkan11Features.uniformAndStorageBuffer16BitAccess == VK_TRUE;
    }
    if (physicalDeviceProperties.apiVersion >= VK_API_VERSION_1_2)
    {
        VkPhysicalDeviceVulkan12Features vulkan12Features = {};
        vulkan12Features.sType                            = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;

        VkPhysicalDeviceFeatures2 physicalDeviceFeatures12 = {};
        physicalDeviceFeatures12.sType                     = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        physicalDeviceFeatures12.pNext                     = &vulkan12Features;
        VulkanWrapper().vkGetPhysicalDeviceFeatures2(backendContext->physicalDevice, &physicalDeviceFeatures12);

        shaderFloat16Supported = vulkan12Features.shaderFloat16 == VK_TRUE;
    }

    // Check for supported extensions.

    for (uint32_t i = 0; i < backendContext->numDeviceExtensions; i++)
    {
        const char* extensionName = backendContext->extensionProperties[i].extensionName;

        if (strcmp(extensionName, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME) == 0)
        {
            // check if we the max subgroup size allows us to use wave64
            VkPhysicalDeviceSubgroupSizeControlProperties subgroupSizeControlProperties = {};
            subgroupSizeControlProperties.sType                                         = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES;

            VkPhysicalDeviceProperties2 deviceProperties2 = {};
            deviceProperties2.sType                       = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            deviceProperties2.pNext                       = &subgroupSizeControlProperties;
            VulkanWrapper().vkGetPhysicalDeviceProperties2(backendContext->physicalDevice, &deviceProperties2);

            deviceCapabilities->waveLaneCountMin = subgroupSizeControlProperties.minSubgroupSize;
            deviceCapabilities->waveLaneCountMax = subgroupSizeControlProperties.maxSubgroupSize;
        }
        else if (strcmp(extensionName, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME) == 0 && physicalDeviceProperties.apiVersion < VK_API_VERSION_1_2)
        {
            // check for fp16 support
            VkPhysicalDeviceShaderFloat16Int8Features shaderFloat16Int8Features = {};
            shaderFloat16Int8Features.sType                                     = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES;

            VkPhysicalDeviceFeatures2 physicalDeviceFeatures2 = {};
            physicalDeviceFeatures2.sType                     = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            physicalDeviceFeatures2.pNext                     = &shaderFloat16Int8Features;

            VulkanWrapper().vkGetPhysicalDeviceFeatures2(backendContext->physicalDevice, &physicalDeviceFeatures2);

            shaderFloat16Supported = shaderFloat16Int8Features.shaderFloat16 == VK_TRUE;
        }
        else if (strcmp(extensionName, VK_KHR_16BIT_STORAGE_EXTENSION_NAME) == 0 && physicalDeviceProperties.apiVersion < VK_API_VERSION_1_1)
        {
            VkPhysicalDevice16BitStorageFeatures storageFeatures = {};
            storageFeatures.sType                                = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES;

            VkPhysicalDeviceFeatures2 physicalDeviceFeatures2 = {};
            physicalDeviceFeatures2.sType                     = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            physicalDeviceFeatures2.pNext                     = &storageFeatures;

            VulkanWrapper().vkGetPhysicalDeviceFeatures2(backendContext->physicalDevice, &physicalDeviceFeatures2);

            storageBuffer16BitAccessSupported           = storageFeatures.storageBuffer16BitAccess == VK_TRUE;
            uniformAndStorageBuffer16BitAccessSupported = storageFeatures.uniformAndStorageBuffer16BitAccess == VK_TRUE;
        }
        else if (strcmp(extensionName, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) == 0)
        {
            // check for ray tracing support
            VkPhysicalDeviceAccelerationStructureFeaturesKHR accelerationStructureFeatures = {};
            accelerationStructureFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;

            VkPhysicalDeviceFeatures2 physicalDeviceFeatures2 = {};
            physicalDeviceFeatures2.sType                     = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            physicalDeviceFeatures2.pNext                     = &accelerationStructureFeatures;

            VulkanWrapper().vkGetPhysicalDeviceFeatures2(backendContext->physicalDevice, &physicalDeviceFeatures2);

            deviceCapabilities->raytracingSupported = (bool)accelerationStructureFeatures.accelerationStructure;
        }
        else if (strcmp(extensionName, VK_AMD_DEVICE_COHERENT_MEMORY_EXTENSION_NAME) == 0)
        {
            // check for coherent memory support
            VkPhysicalDeviceCoherentMemoryFeaturesAMD coherentMemoryFeatures = {};
            coherentMemoryFeatures.sType                                     = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COHERENT_MEMORY_FEATURES_AMD;

            VkPhysicalDeviceFeatures2 physicalDeviceFeatures2 = {};
            physicalDeviceFeatures2.sType                     = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            physicalDeviceFeatures2.pNext                     = &coherentMemoryFeatures;

            VulkanWrapper().vkGetPhysicalDeviceFeatures2(backendContext->physicalDevice, &physicalDeviceFeatures2);

            deviceCapabilities->deviceCoherentMemorySupported = (bool)coherentMemoryFeatures.deviceCoherentMemory;
        }
        else if (strcmp(extensionName, VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME) == 0)
        {
            // no features structure so extension name is enough
            deviceCapabilities->dedicatedAllocationSupported = true;
        }
        else if (strcmp(extensionName, VK_AMD_BUFFER_MARKER_EXTENSION_NAME) == 0)
        {
            // no features structure so extension name is enough
            deviceCapabilities->bufferMarkerSupported = true;
        }
        else if (strcmp(extensionName, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME) == 0)
        {
            // check for extended synchronization support
            VkPhysicalDeviceSynchronization2FeaturesKHR synchronizationFeatures = {};
            synchronizationFeatures.sType                                       = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR;

            VkPhysicalDeviceFeatures2 physicalDeviceFeatures2 = {};
            physicalDeviceFeatures2.sType                     = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            physicalDeviceFeatures2.pNext                     = &synchronizationFeatures;

            VulkanWrapper().vkGetPhysicalDeviceFeatures2(backendContext->physicalDevice, &physicalDeviceFeatures2);

            deviceCapabilities->extendedSynchronizationSupported = (bool)synchronizationFeatures.synchronization2;
        }
        else if (strcmp(extensionName, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME) == 0)
        {
            // check for coherent memory support
            VkPhysicalDeviceDescriptorIndexingFeatures descriptorIndexingFeatures = {};
            descriptorIndexingFeatures.sType                                      = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES;

            VkPhysicalDeviceFeatures2 physicalDeviceFeatures2 = {};
            physicalDeviceFeatures2.sType                     = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            physicalDeviceFeatures2.pNext                     = &descriptorIndexingFeatures;

            VulkanWrapper().vkGetPhysicalDeviceFeatures2(backendContext->physicalDevice, &physicalDeviceFeatures2);

            deviceCapabilities->shaderStorageBufferArrayNonUniformIndexing = (bool)descriptorIndexingFeatures.shaderStorageBufferArrayNonUniformIndexing;
        }
        else if (strcmp(extensionName, VK_ARM_TENSORS_EXTENSION_NAME) == 0)
        {
            // no features structure so extension name is enough
            deviceCapabilities->tensorSupported = true;

            VkPhysicalDeviceTensorPropertiesARM tensorProps = {};
            tensorProps.sType                               = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TENSOR_PROPERTIES_ARM;
            tensorProps.pNext                               = nullptr;

            VkPhysicalDeviceProperties2 deviceProperties2 = {};
            deviceProperties2.sType                       = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            deviceProperties2.pNext                       = &tensorProps;

            VulkanWrapper().vkGetPhysicalDeviceProperties2(backendContext->physicalDevice, &deviceProperties2);

            deviceCapabilities->computeSupportTensor  = static_cast<bool>(tensorProps.shaderTensorSupportedStages & VK_SHADER_STAGE_COMPUTE_BIT);
            deviceCapabilities->fragmentSupportTensor = static_cast<bool>(tensorProps.shaderTensorSupportedStages & VK_SHADER_STAGE_FRAGMENT_BIT);
        }
        else if (strcmp(extensionName, VK_ARM_DATA_GRAPH_EXTENSION_NAME) == 0)
        {
            // no features structure so extension name is enough
            deviceCapabilities->dataGraphSupported = true;
        }
        else if (strcmp(extensionName, VK_ARM_DATA_GRAPH_OPTICAL_FLOW_EXTENSION_NAME) == 0)
        {
            // Check whether the data graph optical flow feature is supported.
            VkPhysicalDeviceDataGraphOpticalFlowFeaturesARM dataGraphOpticalFlowFeatures = {};
            dataGraphOpticalFlowFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DATA_GRAPH_OPTICAL_FLOW_FEATURES_ARM;

            VkPhysicalDeviceFeatures2 physicalDeviceFeatures2 = {};
            physicalDeviceFeatures2.sType                     = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            physicalDeviceFeatures2.pNext                     = &dataGraphOpticalFlowFeatures;

            VulkanWrapper().vkGetPhysicalDeviceFeatures2(backendContext->physicalDevice, &physicalDeviceFeatures2);
            deviceCapabilities->dataGraphOFSupported = static_cast<bool>(dataGraphOpticalFlowFeatures.dataGraphOpticalFlow);

            // Check the detailed properties of the data graph optical flow.
            if (deviceCapabilities->dataGraphOFSupported)
            {
                VkQueueFamilyDataGraphOpticalFlowPropertiesARM dataGraphOFProperties = {};
                dataGraphOFProperties.sType                                          = VK_STRUCTURE_TYPE_QUEUE_FAMILY_DATA_GRAPH_OPTICAL_FLOW_PROPERTIES_ARM;

                const auto queryQueueFamilyDataGraphOpProperties = VulkanWrapper().vkGetPhysicalDeviceQueueFamilyDataGraphEngineOperationPropertiesARM;
                if (!queryQueueFamilyDataGraphOpProperties)
                {
                    // Extension is exposed but the query entrypoint is not available.
                    deviceCapabilities->dataGraphOFSupported = false;
                    continue;
                }

                uint32_t queueFamilyCount = 0;
                VulkanWrapper().vkGetPhysicalDeviceQueueFamilyProperties(backendContext->physicalDevice, &queueFamilyCount, nullptr);

                for (uint32_t queueFamilyIndex = 0; queueFamilyIndex < queueFamilyCount; ++queueFamilyIndex)
                {
                    VkQueueFamilyDataGraphPropertiesARM queueFamilyDataGraphProperties = {};
                    queueFamilyDataGraphProperties.sType                               = VK_STRUCTURE_TYPE_QUEUE_FAMILY_DATA_GRAPH_PROPERTIES_ARM;
                    queueFamilyDataGraphProperties.engine.type                         = VK_PHYSICAL_DEVICE_DATA_GRAPH_PROCESSING_ENGINE_TYPE_DEFAULT_ARM;
                    queueFamilyDataGraphProperties.engine.isForeign                    = VK_FALSE;
                    queueFamilyDataGraphProperties.operation.operationType             = VK_PHYSICAL_DEVICE_DATA_GRAPH_OPERATION_TYPE_OPTICAL_FLOW_ARM;
                    ffxCopyBoundedString(queueFamilyDataGraphProperties.operation.name, "OpticalFlow");
                    queueFamilyDataGraphProperties.operation.version = 1;

                    const VkResult queryRes = queryQueueFamilyDataGraphOpProperties(backendContext->physicalDevice,
                                                                                    queueFamilyIndex,
                                                                                    &queueFamilyDataGraphProperties,
                                                                                    reinterpret_cast<VkBaseOutStructure*>(&dataGraphOFProperties));

                    if (queryRes == VK_SUCCESS)
                    {
                        deviceCapabilities->costSupported            = static_cast<bool>(dataGraphOFProperties.costSupported);
                        deviceCapabilities->hintSupported            = static_cast<bool>(dataGraphOFProperties.hintSupported);
                        deviceCapabilities->supportedHintGridSizes   = static_cast<uint32_t>(dataGraphOFProperties.supportedHintGridSizes);
                        deviceCapabilities->supportedOutputGridSizes = static_cast<uint32_t>(dataGraphOFProperties.supportedOutputGridSizes);
                        deviceCapabilities->dataGraphOFMinWidth      = dataGraphOFProperties.minWidth;
                        deviceCapabilities->dataGraphOFMinHeight     = dataGraphOFProperties.minHeight;
                        deviceCapabilities->dataGraphOFMaxWidth      = dataGraphOFProperties.maxWidth;
                        deviceCapabilities->dataGraphOFMaxHeight     = dataGraphOFProperties.maxHeight;
                        break;
                    }
                }
            }
        }
    }

    deviceCapabilities->fp16Supported = shaderFloat16Supported && storageBuffer16BitAccessSupported && uniformAndStorageBuffer16BitAccessSupported;

    backendInterface->devCapInitialized = true;
    if (deviceCapabilities != &backendInterface->deviceCapabilities)
    {
        // cache the result
        memcpy(&backendInterface->deviceCapabilities, deviceCapabilities, sizeof(FfxDeviceCapabilities));
        return FFX_OK;
    }

    return FFX_OK;
}

FfxErrorCode DestroyBackendContextVK(FfxInterface* backendInterface, FfxUInt32 effectContextId)
{
    FFX_ASSERT(NULL != backendInterface);
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    FFX_ASSERT(backendContext->refCount > 0);

    // Destroy dynamic and bindless image views before destroying any backing SDK resources
    BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[effectContextId];
    for (uint32_t frameIndex = 0; frameIndex < FFX_MAX_QUEUED_FRAMES; ++frameIndex)
        destroyDynamicViews(backendContext, effectContextId, frameIndex);

    for (uint32_t i = 0; i < effectContext.bindlessTextureSrvHeapSize; ++i)
    {
        const uint32_t viewIndex = effectContext.bindlessTextureSrvHeapStart + i;
        if (backendContext->pResourceViews[viewIndex].imageView != VK_NULL_HANDLE)
        {
            VulkanWrapper().vkDestroyImageView(backendContext->device, backendContext->pResourceViews[viewIndex].imageView, nullptr);
            backendContext->pResourceViews[viewIndex].imageView = VK_NULL_HANDLE;
        }
    }
    effectContext.bindlessTextureSrvHeapStart = 0;
    effectContext.bindlessTextureSrvHeapSize  = 0;

    for (uint32_t i = 0; i < effectContext.bindlessTextureUavHeapSize; ++i)
    {
        const uint32_t viewIndex = effectContext.bindlessTextureUavHeapStart + i;
        if (backendContext->pResourceViews[viewIndex].imageView != VK_NULL_HANDLE)
        {
            VulkanWrapper().vkDestroyImageView(backendContext->device, backendContext->pResourceViews[viewIndex].imageView, nullptr);
            backendContext->pResourceViews[viewIndex].imageView = VK_NULL_HANDLE;
        }
    }
    effectContext.bindlessTextureUavHeapStart = 0;
    effectContext.bindlessTextureUavHeapSize  = 0;

    // Delete any resources allocated by this context
    for (uint32_t currentStaticResourceIndex = effectContextId * FFX_MAX_RESOURCE_COUNT; currentStaticResourceIndex < effectContext.nextStaticResource;
         ++currentStaticResourceIndex)
    {
        if (backendContext->pResources[currentStaticResourceIndex].imageResource != VK_NULL_HANDLE)
        {
            FFX_ASSERT_MESSAGE(false,
                               "FFXInterface: Vulkan: SDK Resource was not destroyed prior to destroying the backend context. There is a resource leak.");
            FfxResourceInternal internalResource = {static_cast<int32_t>(currentStaticResourceIndex)};
            DestroyResourceVK(backendInterface, internalResource, effectContextId);
        }
    }

    // clean up descriptor set layouts
    if (effectContext.bindlessTextureSrvDescriptorSetLayout)
    {
        VulkanWrapper().vkFreeDescriptorSets(backendContext->device, effectContext.bindlessDescriptorPool, 1, &effectContext.bindlessTextureSrvDescriptorSet);
        VulkanWrapper().vkDestroyDescriptorSetLayout(backendContext->device, effectContext.bindlessTextureSrvDescriptorSetLayout, VK_NULL_HANDLE);
        effectContext.bindlessTextureSrvDescriptorSetLayout = VK_NULL_HANDLE;
    }

    if (effectContext.bindlessBufferSrvDescriptorSetLayout)
    {
        VulkanWrapper().vkFreeDescriptorSets(backendContext->device, effectContext.bindlessDescriptorPool, 1, &effectContext.bindlessBufferSrvDescriptorSet);
        VulkanWrapper().vkDestroyDescriptorSetLayout(backendContext->device, effectContext.bindlessBufferSrvDescriptorSetLayout, VK_NULL_HANDLE);
        effectContext.bindlessBufferSrvDescriptorSetLayout = VK_NULL_HANDLE;
    }

    if (effectContext.bindlessTextureUavDescriptorSetLayout)
    {
        VulkanWrapper().vkFreeDescriptorSets(backendContext->device, effectContext.bindlessDescriptorPool, 1, &effectContext.bindlessTextureUavDescriptorSet);
        VulkanWrapper().vkDestroyDescriptorSetLayout(backendContext->device, effectContext.bindlessTextureUavDescriptorSetLayout, VK_NULL_HANDLE);
        effectContext.bindlessTextureUavDescriptorSetLayout = VK_NULL_HANDLE;
    }

    if (effectContext.bindlessBufferUavDescriptorSetLayout)
    {
        VulkanWrapper().vkFreeDescriptorSets(backendContext->device, effectContext.bindlessDescriptorPool, 1, &effectContext.bindlessBufferUavDescriptorSet);
        VulkanWrapper().vkDestroyDescriptorSetLayout(backendContext->device, effectContext.bindlessBufferUavDescriptorSetLayout, VK_NULL_HANDLE);
        effectContext.bindlessBufferUavDescriptorSetLayout = VK_NULL_HANDLE;
    }

    if (effectContext.bindlessDescriptorPool)
    {
        VulkanWrapper().vkDestroyDescriptorPool(backendContext->device, effectContext.bindlessDescriptorPool, VK_NULL_HANDLE);
        effectContext.bindlessTextureSrvDescriptorSetLayout = VK_NULL_HANDLE;
    }

    // Free up for use by another context
    effectContext.nextStaticResource = 0;
    effectContext.active             = false;

    // Reclaim trailing bindless view slots no longer referenced by any active context
    uint32_t maxBindlessEnd = backendContext->maxEffectContexts * FFX_MAX_QUEUED_FRAMES * FFX_MAX_RESOURCE_COUNT * 2;
    for (uint32_t i = 0; i < backendContext->maxEffectContexts; ++i)
    {
        const BackendContext_VK::EffectContext& other = backendContext->pEffectContexts[i];
        if (!other.active)
            continue;
        if (other.bindlessTextureSrvHeapSize > 0)
            maxBindlessEnd = FFX_MAXIMUM(maxBindlessEnd, other.bindlessTextureSrvHeapStart + other.bindlessTextureSrvHeapSize);
        if (other.bindlessTextureUavHeapSize > 0)
            maxBindlessEnd = FFX_MAXIMUM(maxBindlessEnd, other.bindlessTextureUavHeapStart + other.bindlessTextureUavHeapSize);
    }
    backendContext->bindlessBase = maxBindlessEnd;

    // Decrement ref count
    --backendContext->refCount;

    if (!backendContext->refCount)
    {
        // clean up descriptor pool
        VulkanWrapper().vkDestroyDescriptorPool(backendContext->device, backendContext->descriptorPool, VK_NULL_HANDLE);
        backendContext->descriptorPool = VK_NULL_HANDLE;

        // clean up dynamic uniform buffer & memory
        destroyDynamicUniformBufferVK(backendContext);

        backendContext->device         = VK_NULL_HANDLE;
        backendContext->physicalDevice = VK_NULL_HANDLE;

        resetBackendContext(backendContext);
    }

    return FFX_OK;
}

static bool validateTensorSurfaceFormat(FfxInterface* backendInterface, FfxSurfaceFormat format)
{
    BackendContext_VK*         backendContext           = (BackendContext_VK*)backendInterface->scratchBuffer;
    VkPhysicalDeviceProperties physicalDeviceProperties = {};
    VulkanWrapper().vkGetPhysicalDeviceProperties(backendContext->physicalDevice, &physicalDeviceProperties);
    bool res = true;

    //Validate tensor format
    //Current Mali GPU only support part of FfxSurfaceFormat.
    //Will add more vendor name checking if subsequent mali GPU support different format.
    if (physicalDeviceProperties.vendorID == 0x13B5)  //Vendor: Arm (Mali)
    {
        switch (format)
        {
        case FFX_SURFACE_FORMAT_R8_UINT:
        case FFX_SURFACE_FORMAT_R8_SINT:
        case FFX_SURFACE_FORMAT_R16_UINT:
            res = true;
            break;
        default:
            res = false;
            break;
        }
    }

    return res;
}

static VkTensorTilingARM GetTensorTiling(const bool bufferAliased)
{
    // Buffer aliasing requires LINEAR tiling so the VkBuffer can address the tensor data in a
    // predictable row-major NHWC layout.  OPTIMAL tiling uses an opaque brick/block layout
    // that is not addressable as a flat buffer.
    return bufferAliased ? VK_TENSOR_TILING_LINEAR_ARM : VK_TENSOR_TILING_OPTIMAL_ARM;
}

static FfxErrorCode createResourceImageViews(BackendContext_VK*                backendContext,
                                             BackendContext_VK::EffectContext& effectContext,
                                             BackendContext_VK::Resource*      backendResource,
                                             VkImage                           image,
                                             VkImageViewType                   viewType,
                                             VkFormat                          format)
{
    FFX_ASSERT_MESSAGE(effectContext.nextStaticResourceView + 1 < effectContext.nextDynamicResourceView[0],
                       "FFXInterface: Vulkan: We've run out of resource views. Please increase the size.");
    backendResource->srvViewIndex = effectContext.nextStaticResourceView++;

    VkImageViewCreateInfo imageViewCreateInfo           = {};
    imageViewCreateInfo.sType                           = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    imageViewCreateInfo.viewType                        = viewType;
    imageViewCreateInfo.image                           = image;
    imageViewCreateInfo.format                          = format;
    imageViewCreateInfo.components.r                    = VK_COMPONENT_SWIZZLE_IDENTITY;
    imageViewCreateInfo.components.g                    = VK_COMPONENT_SWIZZLE_IDENTITY;
    imageViewCreateInfo.components.b                    = VK_COMPONENT_SWIZZLE_IDENTITY;
    imageViewCreateInfo.components.a                    = VK_COMPONENT_SWIZZLE_IDENTITY;
    imageViewCreateInfo.subresourceRange.aspectMask     = getImageViewAspect(backendResource->resourceDescription.usage);
    imageViewCreateInfo.subresourceRange.baseMipLevel   = 0;
    imageViewCreateInfo.subresourceRange.levelCount     = backendResource->resourceDescription.mipCount;
    imageViewCreateInfo.subresourceRange.baseArrayLayer = 0;
    imageViewCreateInfo.subresourceRange.layerCount     = VK_REMAINING_ARRAY_LAYERS;

    VkImageViewUsageCreateInfo imageViewUsageCreateInfo = {};
    setupImageViewForSRV(imageViewCreateInfo, imageViewUsageCreateInfo, backendResource->resourceDescription);

    if (VulkanWrapper().vkCreateImageView(
            backendContext->device, &imageViewCreateInfo, nullptr, &backendContext->pResourceViews[backendResource->srvViewIndex].imageView) != VK_SUCCESS)
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateImageView failed for the resource SRV");
    }

#ifdef _DEBUG
    // Vulkan image-view handles are opaque pointers or uint64_t; the debug API accepts their bits.
    setVKObjectName(backendContext->device,
                    VK_OBJECT_TYPE_IMAGE_VIEW,
                    reinterpret_cast<uint64_t>(backendContext->pResourceViews[backendResource->srvViewIndex].imageView),
                    backendResource->resourceName);
#endif

    if (FFX_CONTAINS_FLAG(backendResource->resourceDescription.usage, FFX_RESOURCE_USAGE_UAV))
    {
        const uint32_t uavResourceViewCount = backendResource->resourceDescription.mipCount;
        FFX_ASSERT(effectContext.nextStaticResourceView + uavResourceViewCount < effectContext.nextDynamicResourceView[0]);

        backendResource->uavViewIndex = effectContext.nextStaticResourceView;
        backendResource->uavViewCount = uavResourceViewCount;

        imageViewCreateInfo.pNext = nullptr;
        if (ffxIsSurfaceFormatSRGB(backendResource->resourceDescription.format))
        {
            imageViewCreateInfo.format = ffxGetVKUAVFormatFromSurfaceFormat(backendResource->resourceDescription.format);
        }

        for (uint32_t mip = 0; mip < backendResource->resourceDescription.mipCount; ++mip)
        {
            imageViewCreateInfo.subresourceRange.levelCount   = 1;
            imageViewCreateInfo.subresourceRange.baseMipLevel = mip;

            if (VulkanWrapper().vkCreateImageView(
                    backendContext->device, &imageViewCreateInfo, nullptr, &backendContext->pResourceViews[backendResource->uavViewIndex + mip].imageView) !=
                VK_SUCCESS)
            {
                return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateImageView failed for a resource UAV");
            }
#ifdef _DEBUG
            // Preserve the opaque pointer or uint64_t handle representation for debug naming.
            setVKObjectName(backendContext->device,
                            VK_OBJECT_TYPE_IMAGE_VIEW,
                            reinterpret_cast<uint64_t>(backendContext->pResourceViews[backendResource->uavViewIndex + mip].imageView),
                            backendResource->resourceName);
#endif
        }

        effectContext.nextStaticResourceView += uavResourceViewCount;
    }

    return FFX_OK;
}

static void destroyResourceImageViews(BackendContext_VK* backendContext, BackendContext_VK::Resource& backendResource)
{
    // Destroy SRV
    if (backendResource.srvViewIndex >= 0)
    {
        if (backendContext->pResourceViews[backendResource.srvViewIndex].imageView != VK_NULL_HANDLE)
        {
            VulkanWrapper().vkDestroyImageView(backendContext->device, backendContext->pResourceViews[backendResource.srvViewIndex].imageView, nullptr);
            backendContext->pResourceViews[backendResource.srvViewIndex].imageView = VK_NULL_HANDLE;
        }
        backendResource.srvViewIndex = -1;
    }

    // And UAVs
    if (FFX_CONTAINS_FLAG(backendResource.resourceDescription.usage, FFX_RESOURCE_USAGE_UAV) && backendResource.uavViewIndex >= 0)
    {
        for (uint32_t i = 0; i < backendResource.uavViewCount; ++i)
        {
            if (backendContext->pResourceViews[backendResource.uavViewIndex + i].imageView != VK_NULL_HANDLE)
            {
                VulkanWrapper().vkDestroyImageView(backendContext->device, backendContext->pResourceViews[backendResource.uavViewIndex + i].imageView, nullptr);
                backendContext->pResourceViews[backendResource.uavViewIndex + i].imageView = VK_NULL_HANDLE;
            }
        }
    }

    // Reset indices to resource views
    backendResource.uavViewIndex = -1;
    backendResource.uavViewCount = 0;
}

static FfxErrorCode createAliasedResourceBuffer(
    BackendContext_VK* backendContext, VkDeviceMemory memory, VkDeviceSize size, VkDeviceSize offset, VkBuffer* outBuffer)
{
    VkBufferCreateInfo bufferInfo = {};
    bufferInfo.sType              = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size               = size;
    bufferInfo.usage              = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bufferInfo.sharingMode        = VK_SHARING_MODE_EXCLUSIVE;

    if (VulkanWrapper().vkCreateBuffer(backendContext->device, &bufferInfo, nullptr, outBuffer) != VK_SUCCESS)
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateBuffer failed for the aliased resource");
    }

    if (VulkanWrapper().vkBindBufferMemory(backendContext->device, *outBuffer, memory, offset) != VK_SUCCESS)
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkBindBufferMemory failed for the aliased resource");
    }

    return FFX_OK;
}

static FfxErrorCode CreateTensorResourceVK(BackendContext_VK*                  backendContext,
                                           BackendContext_VK::EffectContext&   effectContext,
                                           BackendContext_VK::Resource*        backendResource,
                                           const FfxCreateResourceDescription* createResourceDescription,
                                           FfxResourceInternal*                outResource)
{
    const VkDevice device     = backendContext->device;
    outResource->alignedWidth = createResourceDescription->resourceDescription.width;

    std::vector<int64_t> dimensions;

    FFX_ASSERT(createResourceDescription->resourceDescription.shapeSize <= 4);
    for (uint32_t i = 0; i < createResourceDescription->resourceDescription.shapeSize; i++)
    {
        switch (i)
        {
        case 0:
            dimensions.push_back(createResourceDescription->resourceDescription.batchSize);
            break;

        case 1:
            dimensions.push_back(createResourceDescription->resourceDescription.height);
            break;

        case 2:
            dimensions.push_back(createResourceDescription->resourceDescription.width);
            break;

        case 3:
            dimensions.push_back(createResourceDescription->resourceDescription.channel);
            break;

        default:
            break;
        }
    }

    const bool imageAliased  = (createResourceDescription->resourceDescription.flags & FFX_RESOURCE_FLAGS_IMAGE_ALIASED) == FFX_RESOURCE_FLAGS_IMAGE_ALIASED;
    const bool bufferAliased = (createResourceDescription->resourceDescription.flags & FFX_RESOURCE_FLAGS_BUFFER_ALIASED) == FFX_RESOURCE_FLAGS_BUFFER_ALIASED;
    // IMAGE_ALIASING_BIT is incompatible with LINEAR (VUID-VkTensorDescriptionARM), so imageAliased and bufferAliased are mutually exclusive
    FFX_ASSERT_MESSAGE(!imageAliased || !bufferAliased, "Cant alias tensor both as image and buffer!");

    VkTensorUsageFlagsARM tensorUsage = VK_TENSOR_USAGE_DATA_GRAPH_BIT_ARM;
    if (imageAliased)
    {
        // Image aliasing with a linearly tiled tensor doesn't need this flag.
        // This is only necessary for VK_TENSOR_TILING_OPTIMAL_ARM
        tensorUsage |= VK_TENSOR_USAGE_IMAGE_ALIASING_BIT_ARM;
    }
    else if (!bufferAliased)
    {
        tensorUsage |= VK_TENSOR_USAGE_SHADER_BIT_ARM;
    }

    const VkTensorDescriptionARM tensorDescription = {VK_STRUCTURE_TYPE_TENSOR_DESCRIPTION_ARM,
                                                      nullptr,
                                                      GetTensorTiling(bufferAliased),
                                                      ffxGetVkFormatFromSurfaceFormat(createResourceDescription->resourceDescription.format),
                                                      createResourceDescription->resourceDescription.shapeSize,
                                                      dimensions.data(),
                                                      nullptr,  // pStrides, the tensor will be packed
                                                      tensorUsage};

    const VkTensorCreateInfoARM tensorCreateInfo = {
        VK_STRUCTURE_TYPE_TENSOR_CREATE_INFO_ARM,
        nullptr,
        0,  // flags
        &tensorDescription,
        VK_SHARING_MODE_EXCLUSIVE,
        0,        // queueFamilyIndexCount
        nullptr,  // pQueueFamilyIndices
    };

    if (VulkanWrapper().vkCreateTensorARM(device, &tensorCreateInfo, nullptr, &backendResource->tensorResource))
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateTensorARM failed");
    }

    // Aliased image initialization
    uint32_t channels = createResourceDescription->resourceDescription.channel;
    VkFormat aliasedFormat =
        imageAliased ? ffxGetVkFormatForTensorAliasedImage(createResourceDescription->resourceDescription.format, channels) : VK_FORMAT_UNDEFINED;
    if (imageAliased)
    {
        VkImageUsageFlags aliasedImageUsage = VK_IMAGE_USAGE_TENSOR_ALIASING_BIT_ARM |  // Aliasing bit required when using optimal tiling.
                                              VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (FFX_CONTAINS_FLAG(createResourceDescription->resourceDescription.usage, FFX_RESOURCE_USAGE_UAV))
        {
            aliasedImageUsage |= VK_IMAGE_USAGE_STORAGE_BIT;
        }

        VkExtent3D              imageOutExtent     = {static_cast<uint32_t>(dimensions[2]), static_cast<uint32_t>(dimensions[1]), 1};
        const VkImageCreateInfo imageOutCreateInfo = {
            VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            nullptr,
            0,  // flags
            VK_IMAGE_TYPE_2D,
            aliasedFormat,
            imageOutExtent,
            1,                        // mipLevels
            1,                        // arrayLayers
            VK_SAMPLE_COUNT_1_BIT,    // samples
            VK_IMAGE_TILING_OPTIMAL,  // See VUID-VkImageCreateInfo-tiling-09711
                                      // If tiling is VK_IMAGE_TILING_LINEAR then VK_IMAGE_USAGE_TENSOR_ALIASING_BIT_ARM must not be set in usage
            aliasedImageUsage,
            VK_SHARING_MODE_EXCLUSIVE,
            0,        // queueFamilyIndexCount
            nullptr,  // pQueueFamilyIndices
            VK_IMAGE_LAYOUT_UNDEFINED};

        if (VulkanWrapper().vkCreateImage(device, &imageOutCreateInfo, nullptr, &backendResource->aliasedTensorImageResource))
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateImage failed for the tensor alias");
        }
    }

#ifdef _DEBUG
    // setVKObjectName(VulkanWrapper(), backendContext->device, VK_OBJECT_TYPE_TENSOR_ARM, (uint64_t)backendResource->tensorResource, backendResource->resourceName);
#endif

    const VkTensorMemoryRequirementsInfoARM tensorMemInfo = {VK_STRUCTURE_TYPE_TENSOR_MEMORY_REQUIREMENTS_INFO_ARM, nullptr, backendResource->tensorResource};

    VkMemoryRequirements2 tensorMemreqs;
    tensorMemreqs.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
    tensorMemreqs.pNext = nullptr;
    VulkanWrapper().vkGetTensorMemoryRequirementsARM(device, &tensorMemInfo, &tensorMemreqs);

    // Capture raw tensor data size before it may be enlarged to fit a co-aliased image.
    const VkDeviceSize tensorDataSize = tensorMemreqs.memoryRequirements.size;

    VkDeviceSize memoryOffset = 0u;

    // Aliased image initialization
    if (imageAliased)
    {
        const VkImageMemoryRequirementsInfo2 imageMemInfo = {
            VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, nullptr, backendResource->aliasedTensorImageResource};
        VkMemoryRequirements2 imageMemReqs = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, nullptr, {}};
        VulkanWrapper().vkGetImageMemoryRequirements2(device, &imageMemInfo, &imageMemReqs);

        // Combine the memory requirements of the optimal-tiled tensor and aliased image.
        // Both resources bind at offset 0 of the shared allocation.
        tensorMemreqs.memoryRequirements.size           = FFX_MAXIMUM(imageMemReqs.memoryRequirements.size, tensorMemreqs.memoryRequirements.size);
        tensorMemreqs.memoryRequirements.alignment      = FFX_MAXIMUM(imageMemReqs.memoryRequirements.alignment, tensorMemreqs.memoryRequirements.alignment);
        tensorMemreqs.memoryRequirements.memoryTypeBits = imageMemReqs.memoryRequirements.memoryTypeBits & tensorMemreqs.memoryRequirements.memoryTypeBits;
    }

    VkMemoryPropertyFlags memoryProperties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

    const FfxErrorCode allocErrorCode = allocateDeviceMemory(backendContext, tensorMemreqs.memoryRequirements, memoryProperties, backendResource);
    if (allocErrorCode != FFX_OK)
    {
        return allocErrorCode;
    }

    const VkBindTensorMemoryInfoARM tensorBindInfo = {
        VK_STRUCTURE_TYPE_BIND_TENSOR_MEMORY_INFO_ARM, nullptr, backendResource->tensorResource, backendResource->deviceMemory, memoryOffset};

    if (VulkanWrapper().vkBindTensorMemoryARM(device, 1, &tensorBindInfo))
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkBindTensorMemoryARM failed");
    }

    if (imageAliased)
    {
        const VkBindImageMemoryInfo bindImageMemoryInfo = {
            VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO, nullptr, backendResource->aliasedTensorImageResource, backendResource->deviceMemory, 0};

        if (VulkanWrapper().vkBindImageMemory2(device, 1, &bindImageMemoryInfo))
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkBindImageMemory2 failed for the tensor alias");
        }
    }

    const VkTensorViewCreateInfoARM tensorViewCreateInfo = {VK_STRUCTURE_TYPE_TENSOR_VIEW_CREATE_INFO_ARM,
                                                            nullptr,
                                                            0,  // flags
                                                            backendResource->tensorResource,
                                                            ffxGetVkFormatFromSurfaceFormat(createResourceDescription->resourceDescription.format)};

    FFX_ASSERT_MESSAGE(effectContext.nextStaticResourceView + 1 < effectContext.nextDynamicResourceView[0],
                       "ffxInterface: Vulkan: We've run out of resource views. Please increase the size.");
    backendResource->tensorViewIndex = effectContext.nextStaticResourceView++;

    if (VulkanWrapper().vkCreateTensorViewARM(
            device, &tensorViewCreateInfo, nullptr, &backendContext->pResourceViews[backendResource->tensorViewIndex].tensorView))
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateTensorViewARM failed");
    }

    if (imageAliased)
    {
        // Tensor channels are encoded in the aliased format, not in the view's array layers.
        const FfxErrorCode errorCode = createResourceImageViews(
            backendContext, effectContext, backendResource, backendResource->aliasedTensorImageResource, VK_IMAGE_VIEW_TYPE_2D, aliasedFormat);
        if (errorCode != FFX_OK)
        {
            return errorCode;
        }
    }

    if (bufferAliased)
    {
        // Create a VkBuffer that shares the tensor's device memory.
        // The tensor is bound at memoryOffset; the buffer starts there and spans exactly the raw tensor data.
        const FfxErrorCode errorCode = createAliasedResourceBuffer(
            backendContext, backendResource->deviceMemory, tensorDataSize, memoryOffset, &backendResource->aliasedTensorBufferResource);
        if (errorCode != FFX_OK)
        {
            return errorCode;
        }

        // Expose tensor width as alignedWidth so shaders can stride correctly.
        const uint32_t shapeSize  = createResourceDescription->resourceDescription.shapeSize;
        outResource->alignedWidth = shapeSize >= 3 ? static_cast<uint32_t>(dimensions[2]) : static_cast<uint32_t>(dimensions.back());
    }

#ifdef _DEBUG
    // setVKObjectName(VulkanWrapper(), backendContext->device, VK_OBJECT_TYPE_TENSOR_VIEW_ARM, (uint64_t)backendContext->pResourceViews[backendResource->tensorViewIndex].tensorView, backendResource->resourceName);
#endif

    backendResource->allocationSize = tensorMemreqs.memoryRequirements.size;
    AddResourceMemoryUsage(effectContext.vramUsage, backendResource->resourceDescription, static_cast<uint64_t>(backendResource->allocationSize));

    return FFX_OK;
}

// create a internal resource that will stay alive until effect gets shut down
FfxErrorCode CreateResourceVK(FfxInterface*                       backendInterface,
                              const FfxCreateResourceDescription* createResourceDescription,
                              FfxUInt32                           effectContextId,
                              FfxResourceInternal*                outResource)
{
    FFX_ASSERT(NULL != backendInterface);
    FFX_ASSERT(NULL != createResourceDescription);
    FFX_ASSERT(NULL != outResource);
    FFX_ASSERT_MESSAGE(createResourceDescription->initData.type != FFX_RESOURCE_INIT_DATA_TYPE_INVALID,
                       "InitData type cannot be FFX_RESOURCE_INIT_DATA_TYPE_INVALID. Please explicitly specify the resource initialization type.");

    BackendContext_VK*                backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    BackendContext_VK::EffectContext& effectContext  = backendContext->pEffectContexts[effectContextId];
    VkDevice                          vkDevice       = backendContext->device;

    FFX_ASSERT(VK_NULL_HANDLE != vkDevice);

    // Setup the resource description
    FfxResourceDescription resourceDesc = createResourceDescription->resourceDescription;
    const auto&            initData     = createResourceDescription->initData;

    if (resourceDesc.type == FFX_RESOURCE_TYPE_TENSOR)
    {
        FFX_ASSERT(validateTensorSurfaceFormat(backendInterface, resourceDesc.format));
    }
    else
    {
        FFX_RETURN_ON_ERROR(!FFX_CONTAINS_FLAG(resourceDesc.usage, FFX_RESOURCE_USAGE_UAV) || ffxCanCreateStorageImageViewVK(resourceDesc),
                            FFX_ERROR_INVALID_ARGUMENT);
        FFX_RETURN_ON_ERROR(ffxIsCubeLayerCountValidVK(resourceDesc) && ffxIsMipCountValidVK(resourceDesc), FFX_ERROR_INVALID_ARGUMENT);
        const bool isImageResource = ffxGetVKImageTypeFromResourceType(resourceDesc.type) != VK_IMAGE_TYPE_MAX_ENUM;
        if (isImageResource)
        {
            const VkImageTiling tiling = (resourceDesc.flags & FFX_RESOURCE_FLAGS_BUFFER_ALIASED) ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL;
            FFX_VALIDATE(validatePacked10FormatUsageVK(backendContext, resourceDesc.format, resourceDesc.usage, tiling));
        }
        if (isImageResource && resourceDesc.mipCount == 0)
            resourceDesc.mipCount = ffxGetFullMipCountVK(resourceDesc);
        FFX_RETURN_ON_ERROR((isImageResource && resourceDesc.mipCount > 0) || (resourceDesc.type == FFX_RESOURCE_TYPE_BUFFER && resourceDesc.width > 0),
                            FFX_ERROR_INVALID_ARGUMENT);

        const bool createsUploadJob =
            initData.type != FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED &&
            (resourceDesc.type != FFX_RESOURCE_TYPE_BUFFER || createResourceDescription->heapType != FFX_HEAP_TYPE_UPLOAD || initData.size == 0);
        if (createsUploadJob && backendContext->gpuJobCount >= FFX_MAX_GPU_JOBS)
            return ffxLogError(FFX_ERROR_INSUFFICIENT_MEMORY, "the GPU job queue is full");
    }

    const uint32_t firstStaticResource     = effectContext.nextStaticResource;
    const uint32_t firstStaticResourceView = effectContext.nextStaticResourceView;
    FFX_ASSERT(effectContext.nextStaticResource + 1 < effectContext.nextDynamicResource);
    outResource->internalIndex                   = effectContext.nextStaticResource++;
    BackendContext_VK::Resource* backendResource = &backendContext->pResources[outResource->internalIndex];
    backendResource->undefinedStateOwnerIndex =
        resourceDesc.type != FFX_RESOURCE_TYPE_BUFFER && resourceDesc.type != FFX_RESOURCE_TYPE_TENSOR ? static_cast<uint32_t>(outResource->internalIndex) : 0;
    backendResource->undefined           = true;   // A flag to make sure the first barrier for this image resource always uses an src layout of undefined
    backendResource->dynamic             = false;  // Not a dynamic resource (need to track them separately for image views)
    backendResource->resourceDescription = resourceDesc;
    backendResource->allocationSize      = 0;

    const FfxResourceStates resourceState =
        ((initData.type != FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED) && (createResourceDescription->heapType != FFX_HEAP_TYPE_UPLOAD))
            ? FFX_RESOURCE_STATE_COPY_DEST
            : createResourceDescription->initialState;
    backendResource->initialState = resourceState;
    backendResource->currentState = resourceState;

#ifdef _DEBUG
    if (createResourceDescription->name)
    {
        ffxCopyBoundedString(backendResource->resourceName, createResourceDescription->name);
    }
#endif

    if (resourceDesc.type == FFX_RESOURCE_TYPE_TENSOR)
    {
        return CreateTensorResourceVK(backendContext, effectContext, backendResource, createResourceDescription, outResource);
    }

    VkMemoryPropertyFlags requiredMemoryProperties;

    switch (createResourceDescription->heapType)
    {
    case FFX_HEAP_TYPE_DEFAULT:
        requiredMemoryProperties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        break;
    case FFX_HEAP_TYPE_UPLOAD:
    case FFX_HEAP_TYPE_READBACK:
        requiredMemoryProperties = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        break;
    default:
        requiredMemoryProperties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        break;
    }

    VkMemoryRequirements memRequirements = {};

    const bool createAliasedBuffer = (resourceDesc.flags & FFX_RESOURCE_FLAGS_BUFFER_ALIASED) == FFX_RESOURCE_FLAGS_BUFFER_ALIASED;

    switch (createResourceDescription->resourceDescription.type)
    {
    case FFX_RESOURCE_TYPE_BUFFER:
    {
        VkBufferCreateInfo bufferInfo = {};
        bufferInfo.sType              = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size               = createResourceDescription->resourceDescription.width;
        bufferInfo.usage              = ffxGetVKBufferUsageFlagsFromResourceUsage(resourceDesc.usage);
        bufferInfo.sharingMode        = VK_SHARING_MODE_EXCLUSIVE;

        if (initData.type != FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED)
            bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

        if (resourceState == FFX_RESOURCE_STATE_COPY_SRC)
            bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;

        if (resourceState == FFX_RESOURCE_STATE_COPY_DEST)
            bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;

        if (VulkanWrapper().vkCreateBuffer(backendContext->device, &bufferInfo, NULL, &backendResource->bufferResource) != VK_SUCCESS)
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateBuffer failed");
        }

#ifdef _DEBUG
        setVKObjectName(backendContext->device, VK_OBJECT_TYPE_BUFFER, (uint64_t)backendResource->bufferResource, backendResource->resourceName);
#endif

        VulkanWrapper().vkGetBufferMemoryRequirements(backendContext->device, backendResource->bufferResource, &memRequirements);

        // allocate the memory
        FfxErrorCode errorCode = allocateDeviceMemory(backendContext, memRequirements, requiredMemoryProperties, backendResource);
        if (FFX_OK != errorCode)
            return ffxLogError(errorCode, "failed to allocate memory for the buffer resource");

        if (VulkanWrapper().vkBindBufferMemory(backendContext->device, backendResource->bufferResource, backendResource->deviceMemory, 0) != VK_SUCCESS)
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkBindBufferMemory failed for the buffer resource");
        }

        // if this is an upload buffer (currently only support upload buffers), copy the data and return
        if (createResourceDescription->heapType == FFX_HEAP_TYPE_UPLOAD && initData.size > 0)
        {
            // only allow copies directly into mapped memory for buffer resources since all texture resources are in optimal tiling
            void* data = NULL;

            if (VulkanWrapper().vkMapMemory(backendContext->device, backendResource->deviceMemory, 0, initData.size, 0, &data) != VK_SUCCESS)
            {
                return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkMapMemory failed for the buffer resource");
            }

            if (initData.type == FFX_RESOURCE_INIT_DATA_TYPE_BUFFER)
                memcpy(data, initData.buffer, initData.size);
            else if (initData.type == FFX_RESOURCE_INIT_DATA_TYPE_VALUE)
                memset(data, initData.value, initData.size);

            // flush mapped range if memory type is not coherant
            if ((backendResource->memoryProperties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0)
            {
                VkMappedMemoryRange memoryRange = {};
                memoryRange.sType               = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
                memoryRange.memory              = backendResource->deviceMemory;
                memoryRange.size                = initData.size;

                VulkanWrapper().vkFlushMappedMemoryRanges(backendContext->device, 1, &memoryRange);
            }

            VulkanWrapper().vkUnmapMemory(backendContext->device, backendResource->deviceMemory);
            return FFX_OK;
        }

        // TODO ARM: This is rather janky, with the aligned width rework we should also figure this out.
        // A buffer doesn't have a width - but when working in the CT OF component, buffers are aliasing images, so they actually do have a width.
        // This width, however, is _not_ the buffer stride so it needs a different field, or image-buffer aliasing for all buffers whose width is used in the shaders.
        outResource->alignedWidth = createResourceDescription->resourceDescription.stride;

        break;
    }
    case FFX_RESOURCE_TYPE_TEXTURE1D:
    case FFX_RESOURCE_TYPE_TEXTURE2D:
    case FFX_RESOURCE_TYPE_TEXTURE_CUBE:
    case FFX_RESOURCE_TYPE_TEXTURE3D:
    {
        VkImageCreateInfo imageInfo = {};
        imageInfo.sType             = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType         = ffxGetVKImageTypeFromResourceType(createResourceDescription->resourceDescription.type);
        imageInfo.extent.width      = createResourceDescription->resourceDescription.width;
        imageInfo.extent.height =
            createResourceDescription->resourceDescription.type == FFX_RESOURCE_TYPE_TEXTURE1D ? 1 : createResourceDescription->resourceDescription.height;
        imageInfo.extent.depth =
            createResourceDescription->resourceDescription.type == FFX_RESOURCE_TYPE_TEXTURE3D ? createResourceDescription->resourceDescription.depth : 1;
        imageInfo.mipLevels   = backendResource->resourceDescription.mipCount;
        imageInfo.arrayLayers = (createResourceDescription->resourceDescription.type == FFX_RESOURCE_TYPE_TEXTURE1D ||
                                 createResourceDescription->resourceDescription.type == FFX_RESOURCE_TYPE_TEXTURE2D ||
                                 createResourceDescription->resourceDescription.type == FFX_RESOURCE_TYPE_TEXTURE_CUBE)
                                    ? createResourceDescription->resourceDescription.depth
                                    : 1;
        imageInfo.format        = getVkFormatFromSurfaceFormatAndUsage(createResourceDescription->resourceDescription.format, resourceDesc.usage);
        imageInfo.tiling        = createAliasedBuffer ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL;  // GetImageSubresourceLayout requires linear tiling
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        imageInfo.usage         = getVKImageCreateUsageFlagsFromResourceUsage(resourceDesc.usage);
        imageInfo.samples       = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
        if (createResourceDescription->resourceDescription.type == FFX_RESOURCE_TYPE_TEXTURE_CUBE)
            imageInfo.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;

        if (FFX_CONTAINS_FLAG(resourceDesc.usage, FFX_RESOURCE_USAGE_UAV) && ffxIsSurfaceFormatSRGB(createResourceDescription->resourceDescription.format))
        {
            imageInfo.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            imageInfo.format = ffxGetVkFormatFromSurfaceFormat(ffxGetSurfaceFormatFromGamma(createResourceDescription->resourceDescription.format));
        }

        if (VulkanWrapper().vkCreateImage(backendContext->device, &imageInfo, nullptr, &backendResource->imageResource) != VK_SUCCESS)
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateImage failed");
        }

#ifdef _DEBUG
        setVKObjectName(backendContext->device, VK_OBJECT_TYPE_IMAGE, (uint64_t)backendResource->imageResource, backendResource->resourceName);
#endif

        VulkanWrapper().vkGetImageMemoryRequirements(backendContext->device, backendResource->imageResource, &memRequirements);

        // allocate the memory
        FfxErrorCode errorCode = allocateDeviceMemory(backendContext, memRequirements, requiredMemoryProperties, backendResource);
        if (FFX_OK != errorCode)
            return ffxLogError(errorCode, "failed to allocate memory for the image resource");

        if (VulkanWrapper().vkBindImageMemory(backendContext->device, backendResource->imageResource, backendResource->deviceMemory, 0) != VK_SUCCESS)
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkBindImageMemory failed for the image resource");
        }
        outResource->alignedWidth = createResourceDescription->resourceDescription.width;

        break;
    }
    default:
        FFX_ASSERT_MESSAGE(false, "FFXInterface: Vulkan: Unsupported resource type creation requested.");
        break;
    }

    // Create SRVs and UAVs
    switch (createResourceDescription->resourceDescription.type)
    {
    case FFX_RESOURCE_TYPE_BUFFER:
        break;
    case FFX_RESOURCE_TYPE_TEXTURE1D:
    case FFX_RESOURCE_TYPE_TEXTURE2D:
    case FFX_RESOURCE_TYPE_TEXTURE_CUBE:
    case FFX_RESOURCE_TYPE_TEXTURE3D:
    {
        const bool            requestArrayView = FFX_CONTAINS_FLAG(backendResource->resourceDescription.usage, FFX_RESOURCE_USAGE_ARRAYVIEW);
        const VkImageViewType viewType         = ffxGetVKImageViewTypeFromResourceDescription(backendResource->resourceDescription, requestArrayView);

        const VkFormat format =
            getVkFormatFromSurfaceFormatAndUsage(createResourceDescription->resourceDescription.format, backendResource->resourceDescription.usage);
        const FfxErrorCode errorCode =
            createResourceImageViews(backendContext, effectContext, backendResource, backendResource->imageResource, viewType, format);
        if (errorCode != FFX_OK)
        {
            return errorCode;
        }

        if (createAliasedBuffer)
        {
            // imageResource is created with VK_IMAGE_TILING_LINEAR when createAliasedBuffer is true.
            // We need to be carefull about the case where width != stride
            VkImageSubresource  subResource{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
            VkSubresourceLayout subResourceLayout;
            VulkanWrapper().vkGetImageSubresourceLayout(backendContext->device, backendResource->imageResource, &subResource, &subResourceLayout);
            outResource->alignedWidth = static_cast<uint32_t>(subResourceLayout.rowPitch /
                                                              ffxGetBytesPerElementFromSurfaceFormat(createResourceDescription->resourceDescription.format));

            const FfxErrorCode aliasErrorCode =
                createAliasedResourceBuffer(backendContext, backendResource->deviceMemory, subResourceLayout.size, 0, &backendResource->aliasedBufferResource);
            if (aliasErrorCode != FFX_OK)
            {
                return aliasErrorCode;
            }
        }
        break;
    }
    default:
        FFX_ASSERT_MESSAGE(false, "FFXInterface: Vulkan: Unsupported resource view type creation requested.");
        break;
    }

    // create upload resource and upload job if needed
    if (initData.type != FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED)
    {
        FfxResourceInternal copySrc{};
        copySrc.internalIndex                   = -1;
        FfxCreateResourceDescription uploadDesc = {*createResourceDescription};
        uploadDesc.heapType                     = FFX_HEAP_TYPE_UPLOAD;
        uploadDesc.resourceDescription.type     = FFX_RESOURCE_TYPE_BUFFER;
        uploadDesc.resourceDescription.width    = static_cast<uint32_t>(initData.size);
        uploadDesc.resourceDescription.usage    = FFX_RESOURCE_USAGE_READ_ONLY;
        uploadDesc.initialState                 = FFX_RESOURCE_STATE_GENERIC_READ;
        uploadDesc.initData                     = createResourceDescription->initData;

        const FfxErrorCode uploadResourceError = backendInterface->fpCreateResource(backendInterface, &uploadDesc, effectContextId, &copySrc);
        if (uploadResourceError != FFX_OK)
        {
            if (copySrc.internalIndex >= static_cast<int32_t>(firstStaticResource))
                DestroyResourceVK(backendInterface, copySrc, effectContextId);
            DestroyResourceVK(backendInterface, *outResource, effectContextId);
            effectContext.nextStaticResource     = firstStaticResource;
            effectContext.nextStaticResourceView = firstStaticResourceView;
            return uploadResourceError;
        }

        // setup the upload job
        FfxGpuJobDescription copyJob = {FFX_GPU_JOB_COPY};
#ifdef FFX_DEBUG
        ffxCopyBoundedString(copyJob.jobLabel, "Resource Initialization Copy");
#endif
        copyJob.copyJobDescriptor.src       = copySrc;
        copyJob.copyJobDescriptor.dst       = *outResource;
        copyJob.copyJobDescriptor.srcOffset = 0;
        copyJob.copyJobDescriptor.dstOffset = 0;
        copyJob.copyJobDescriptor.size      = 0;

        const FfxErrorCode scheduleError = backendInterface->fpScheduleGpuJob(backendInterface, &copyJob);
        if (scheduleError != FFX_OK)
        {
            DestroyResourceVK(backendInterface, copySrc, effectContextId);
            DestroyResourceVK(backendInterface, *outResource, effectContextId);
            effectContext.nextStaticResource     = firstStaticResource;
            effectContext.nextStaticResourceView = firstStaticResourceView;
            return scheduleError;
        }
    }

    backendResource->allocationSize = memRequirements.size;
    AddResourceMemoryUsage(effectContext.vramUsage, backendResource->resourceDescription, static_cast<uint64_t>(backendResource->allocationSize));

    return FFX_OK;
}

FfxErrorCode DestroyResourceVK(FfxInterface* backendInterface, FfxResourceInternal resource, FfxUInt32 effectContextId)
{
    FFX_ASSERT(backendInterface != nullptr);
    BackendContext_VK*                backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    BackendContext_VK::EffectContext& effectContext  = backendContext->pEffectContexts[effectContextId];

    if ((resource.internalIndex >= int32_t(effectContextId * FFX_MAX_RESOURCE_COUNT)) && (resource.internalIndex < int32_t(effectContext.nextStaticResource)))
    {
        BackendContext_VK::Resource& backgroundResource = backendContext->pResources[resource.internalIndex];

        if (backgroundResource.resourceDescription.type == FFX_RESOURCE_TYPE_BUFFER)
        {
            // Destroy the resource
            if (backgroundResource.bufferResource != VK_NULL_HANDLE)
            {
                VulkanWrapper().vkDestroyBuffer(backendContext->device, backgroundResource.bufferResource, nullptr);
                backgroundResource.bufferResource = VK_NULL_HANDLE;
            }
        }
        else if (backgroundResource.resourceDescription.type == FFX_RESOURCE_TYPE_TENSOR)
        {
            // Destroy tensor view
            if (backgroundResource.tensorViewIndex >= 0)
            {
                if (backendContext->pResourceViews[backgroundResource.tensorViewIndex].tensorView != VK_NULL_HANDLE)
                {
                    VulkanWrapper().vkDestroyTensorViewARM(
                        backendContext->device, backendContext->pResourceViews[backgroundResource.tensorViewIndex].tensorView, nullptr);
                    backendContext->pResourceViews[backgroundResource.tensorViewIndex].tensorView = VK_NULL_HANDLE;
                }
                backgroundResource.tensorViewIndex = -1;
            }
            // Destroy the tensor
            if (backgroundResource.tensorResource != VK_NULL_HANDLE)
            {
                VulkanWrapper().vkDestroyTensorARM(backendContext->device, backgroundResource.tensorResource, nullptr);
                backgroundResource.tensorResource = VK_NULL_HANDLE;
            }

            const auto flags         = backgroundResource.resourceDescription.flags;
            const bool imageAliased  = (flags & FFX_RESOURCE_FLAGS_IMAGE_ALIASED) == FFX_RESOURCE_FLAGS_IMAGE_ALIASED;
            const bool bufferAliased = (flags & FFX_RESOURCE_FLAGS_BUFFER_ALIASED) == FFX_RESOURCE_FLAGS_BUFFER_ALIASED;

            if (imageAliased && backgroundResource.aliasedTensorImageResource != VK_NULL_HANDLE)
            {
                destroyResourceImageViews(backendContext, backgroundResource);

                VulkanWrapper().vkDestroyImage(backendContext->device, backgroundResource.aliasedTensorImageResource, nullptr);
                backgroundResource.aliasedTensorImageResource = VK_NULL_HANDLE;
            }

            // Destroy aliased buffer
            if (bufferAliased && backgroundResource.aliasedTensorBufferResource != VK_NULL_HANDLE)
            {
                VulkanWrapper().vkDestroyBuffer(backendContext->device, backgroundResource.aliasedTensorBufferResource, nullptr);
                backgroundResource.aliasedTensorBufferResource = VK_NULL_HANDLE;
            }
        }
        else
        {
            destroyResourceImageViews(backendContext, backgroundResource);

            // Destroy the resource
            if (backgroundResource.imageResource != VK_NULL_HANDLE)
            {
                VulkanWrapper().vkDestroyImage(backendContext->device, backgroundResource.imageResource, nullptr);
                backgroundResource.imageResource = VK_NULL_HANDLE;
                // Destroy aliased buffer
                if (backgroundResource.aliasedBufferResource != VK_NULL_HANDLE)
                {
                    VulkanWrapper().vkDestroyBuffer(backendContext->device, backgroundResource.aliasedBufferResource, nullptr);
                    backgroundResource.aliasedBufferResource = VK_NULL_HANDLE;
                }
            }
        }

        if (backgroundResource.deviceMemory)
        {
            VulkanWrapper().vkFreeMemory(backendContext->device, backgroundResource.deviceMemory, nullptr);
            backgroundResource.deviceMemory = VK_NULL_HANDLE;

            RemoveResourceMemoryUsage(
                effectContext.vramUsage, backgroundResource.resourceDescription, static_cast<uint64_t>(backgroundResource.allocationSize));
            backgroundResource.allocationSize = 0;
        }
    }

    return FFX_OK;
}

FfxErrorCode MapResourceVK(FfxInterface* backendInterface, FfxResourceInternal resource, void** ptr)
{
    FFX_ASSERT(NULL != backendInterface);

    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    BackendContext_VK::Resource* res = &backendContext->pResources[resource.internalIndex];

    if ((VulkanWrapper().vkMapMemory(backendContext->device, res->deviceMemory, 0, res->resourceDescription.size, 0, ptr) != VK_SUCCESS))
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkMapMemory failed for the resource");

    return FFX_OK;
}

FfxErrorCode UnmapResourceVK(FfxInterface* backendInterface, FfxResourceInternal resource)
{
    FFX_ASSERT(NULL != backendInterface);

    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    BackendContext_VK::Resource* res = &backendContext->pResources[resource.internalIndex];

    VulkanWrapper().vkUnmapMemory(backendContext->device, res->deviceMemory);

    return FFX_OK;
}

FfxErrorCode RegisterResourceVK(FfxInterface*        backendInterface,
                                const FfxResource*   inFfxResource,
                                FfxUInt32            effectContextId,
                                FfxResourceInternal* outFfxResourceInternal)
{
    FFX_ASSERT(NULL != backendInterface);
    BackendContext_VK*                backendContext = (BackendContext_VK*)(backendInterface->scratchBuffer);
    BackendContext_VK::EffectContext& effectContext  = backendContext->pEffectContexts[effectContextId];

    if (inFfxResource->resource == nullptr)
    {
        outFfxResourceInternal->internalIndex = 0;  // Always maps to FFX_<feature>_RESOURCE_IDENTIFIER_NULL;
        return FFX_OK;
    }
    FFX_RETURN_ON_ERROR(
        !FFX_CONTAINS_FLAG(inFfxResource->description.usage, FFX_RESOURCE_USAGE_UAV) || ffxCanCreateStorageImageViewVK(inFfxResource->description),
        FFX_ERROR_INVALID_ARGUMENT);
    FFX_RETURN_ON_ERROR(ffxIsCubeLayerCountValidVK(inFfxResource->description) && ffxIsMipCountValidVK(inFfxResource->description), FFX_ERROR_INVALID_ARGUMENT);

    // Reclaim dynamic image views from the previous wraparound of this frame slot
    // after the caller has synchronized in-flight submissions for the reused frame.
    if (effectContext.nextDynamicResource == getDynamicResourcesStartIndex(effectContextId))
    {
        destroyDynamicViews(backendContext, effectContextId, effectContext.frameIndex);
    }

    FFX_ASSERT(effectContext.nextDynamicResource > effectContext.nextStaticResource);
    outFfxResourceInternal->internalIndex = effectContext.nextDynamicResource--;

    //bool setupDynamicResource = false;
    BackendContext_VK::Resource* backendResource = &backendContext->pResources[outFfxResourceInternal->internalIndex];

    // Start by seeing if this entry is empty, as that triggers an automatic setup of a new dynamic resource
    /*if (backendResource->uavViewIndex < 0 && backendResource->srvViewIndex < 0)
    {
        setupDynamicResource = true;
    }

    // If not a new resource, does it match what's current slotted for this dynamic resource
    if (!setupDynamicResource)
    {
        // If this is us, just return as everything is setup as needed
        if ((backendResource->resourceDescription.type == FFX_RESOURCE_TYPE_BUFFER && backendResource->bufferResource == (VkBuffer)inFfxResource->resource) ||
            (backendResource->resourceDescription.type != FFX_RESOURCE_TYPE_BUFFER && backendResource->imageResource == (VkImage)inFfxResource->resource))
            return FFX_OK;

        // If this isn't us, search until we either find our entry or an empty resource
        outFfxResourceInternal->internalIndex = (effectContextId * FFX_MAX_RESOURCE_COUNT) + FFX_MAX_RESOURCE_COUNT - 1;
        while (!setupDynamicResource)
        {
            FFX_ASSERT(outFfxResourceInternal->internalIndex > effectContext.nextStaticResource); // Safety check while iterating
            backendResource = &backendContext->pResources[outFfxResourceInternal->internalIndex];

            // Is this us?
            if ((backendResource->resourceDescription.type == FFX_RESOURCE_TYPE_BUFFER && backendResource->bufferResource == (VkBuffer)inFfxResource->resource) ||
                (backendResource->resourceDescription.type != FFX_RESOURCE_TYPE_BUFFER && backendResource->imageResource == (VkImage)inFfxResource->resource))
            {
                 copyResourceState(backendResource, inFfxResource);
                 return FFX_OK;
            }

            // Empty?
            if (backendResource->uavViewIndex == -1 && backendResource->srvViewIndex == -1)
            {
                setupDynamicResource = true;
                break;
            }

            --outFfxResourceInternal->internalIndex;
        }
    }*/

    // If we got here, we are setting up a new dynamic entry
    backendResource->resourceDescription = inFfxResource->description;
    if (backendResource->resourceDescription.mipCount == 0 &&
        ffxGetVKImageTypeFromResourceType(backendResource->resourceDescription.type) != VK_IMAGE_TYPE_MAX_ENUM)
        backendResource->resourceDescription.mipCount = ffxGetFullMipCountVK(backendResource->resourceDescription);
    backendResource->registrationId = ++backendContext->nextResourceRegistrationId;
    if (inFfxResource->description.type == FFX_RESOURCE_TYPE_BUFFER)
        backendResource->bufferResource = reinterpret_cast<VkBuffer>(inFfxResource->resource);
    else
        backendResource->imageResource = reinterpret_cast<VkImage>(inFfxResource->resource);

    copyResourceState(backendResource, inFfxResource);
    if (backendResource->undefined && backendResource->resourceDescription.type != FFX_RESOURCE_TYPE_BUFFER &&
        backendResource->resourceDescription.type != FFX_RESOURCE_TYPE_TENSOR)
    {
        backendResource->undefinedStateOwnerIndex = findUndefinedResourceOwner(backendContext, backendResource->imageResource);
    }

#ifdef _DEBUG
    if (inFfxResource->name[0])
    {
        ffxCopyBoundedString(backendResource->resourceName, inFfxResource->name);
    }
#endif

    // the first call of RegisterResource can be identified because

    //////////////////////////////////////////////////////////////////////////
    // Create SRVs and UAVs
    switch (backendResource->resourceDescription.type)
    {
    case FFX_RESOURCE_TYPE_BUFFER:
        break;
    case FFX_RESOURCE_TYPE_TEXTURE1D:
    case FFX_RESOURCE_TYPE_TEXTURE2D:
    case FFX_RESOURCE_TYPE_TEXTURE_CUBE:
    case FFX_RESOURCE_TYPE_TEXTURE3D:
    {
        VkImageViewCreateInfo imageViewCreateInfo = {};
        imageViewCreateInfo.sType                 = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        imageViewCreateInfo.pNext                 = nullptr;

        bool requestArrayView = FFX_CONTAINS_FLAG(backendResource->resourceDescription.usage, FFX_RESOURCE_USAGE_ARRAYVIEW);

        imageViewCreateInfo.viewType = ffxGetVKImageViewTypeFromResourceDescription(backendResource->resourceDescription, requestArrayView);

        imageViewCreateInfo.image = backendResource->imageResource;
        imageViewCreateInfo.format =
            getVkFormatFromSurfaceFormatAndUsage(backendResource->resourceDescription.format, backendResource->resourceDescription.usage);
        imageViewCreateInfo.components.r                    = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.components.g                    = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.components.b                    = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.components.a                    = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.subresourceRange.aspectMask     = getImageViewAspect(backendResource->resourceDescription.usage);
        imageViewCreateInfo.subresourceRange.baseMipLevel   = 0;
        imageViewCreateInfo.subresourceRange.levelCount     = backendResource->resourceDescription.mipCount;
        imageViewCreateInfo.subresourceRange.baseArrayLayer = 0;
        imageViewCreateInfo.subresourceRange.layerCount     = VK_REMAINING_ARRAY_LAYERS;

        // create an image view containing all mip levels for use as an srv
        FFX_ASSERT(effectContext.nextDynamicResourceView[effectContext.frameIndex] >
                   ((effectContext.frameIndex == 0) ? effectContext.nextStaticResourceView
                                                    : getDynamicResourceViewsStartIndex(effectContextId, effectContext.frameIndex - 1)));
        backendResource->srvViewIndex = effectContext.nextDynamicResourceView[effectContext.frameIndex]--;

        VkImageViewUsageCreateInfo imageViewUsageCreateInfo = {};
        setupImageViewForSRV(imageViewCreateInfo, imageViewUsageCreateInfo, backendResource->resourceDescription);

        if (VulkanWrapper().vkCreateImageView(
                backendContext->device, &imageViewCreateInfo, NULL, &backendContext->pResourceViews[backendResource->srvViewIndex].imageView) != VK_SUCCESS)
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateImageView failed for the dynamic resource SRV");
        }
#ifdef _DEBUG
        setVKObjectName(backendContext->device,
                        VK_OBJECT_TYPE_IMAGE_VIEW,
                        (uint64_t)backendContext->pResourceViews[backendResource->srvViewIndex].imageView,
                        backendResource->resourceName);
#endif

        // create image views of individual mip levels for use as a uav
        if (FFX_CONTAINS_FLAG(backendResource->resourceDescription.usage, FFX_RESOURCE_USAGE_UAV))
        {
            const int32_t uavResourceViewCount = backendResource->resourceDescription.mipCount;
            FFX_ASSERT(effectContext.nextDynamicResourceView[effectContext.frameIndex] - uavResourceViewCount + 1 >
                       ((effectContext.frameIndex == 0) ? effectContext.nextStaticResourceView
                                                        : getDynamicResourceViewsStartIndex(effectContextId, effectContext.frameIndex - 1)));
            backendResource->uavViewIndex = effectContext.nextDynamicResourceView[effectContext.frameIndex] - uavResourceViewCount + 1;
            backendResource->uavViewCount = uavResourceViewCount;

            imageViewCreateInfo.format =
                ffxIsSurfaceFormatSRGB(backendResource->resourceDescription.format)
                    ? ffxGetVKUAVFormatFromSurfaceFormat(backendResource->resourceDescription.format)
                    : getVkFormatFromSurfaceFormatAndUsage(backendResource->resourceDescription.format, backendResource->resourceDescription.usage);
            imageViewCreateInfo.pNext = nullptr;

            for (uint32_t mip = 0; mip < backendResource->resourceDescription.mipCount; ++mip)
            {
                imageViewCreateInfo.subresourceRange.levelCount   = 1;
                imageViewCreateInfo.subresourceRange.baseMipLevel = mip;

                if (VulkanWrapper().vkCreateImageView(
                        backendContext->device, &imageViewCreateInfo, NULL, &backendContext->pResourceViews[backendResource->uavViewIndex + mip].imageView) !=
                    VK_SUCCESS)
                {
                    return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateImageView failed for a dynamic resource UAV");
                }
#ifdef _DEBUG
                setVKObjectName(backendContext->device,
                                VK_OBJECT_TYPE_IMAGE_VIEW,
                                (uint64_t)backendContext->pResourceViews[backendResource->uavViewIndex + mip].imageView,
                                backendResource->resourceName);
#endif
            }
            effectContext.nextDynamicResourceView[effectContext.frameIndex] -= uavResourceViewCount;
        }
        break;
    }
    default:
        FFX_ASSERT_MESSAGE(false, "FFXInterface: Vulkan: Unsupported resource view type creation requested.");
        break;
    }

    return FFX_OK;
}

FfxResource GetResourceVK(FfxInterface* backendInterface, FfxResourceInternal inResource)
{
    FFX_ASSERT(nullptr != backendInterface);
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    FfxResourceDescription ffxResDescription = backendInterface->fpGetResourceDescription(backendInterface, inResource);

    BackendContext_VK::Resource& backendResource = backendContext->pResources[inResource.internalIndex];
    const bool                   undefined       = getUndefinedResourceOwner(backendContext, backendResource).undefined;
    FfxResource                  resource        = {};
    resource.resource                            = reinterpret_cast<void*>(backendResource.imageResource);

    // If the internal resource state is undefined, that means we are importing a resource that
    // has not yet been initialized, so we will flag it as such to finish initializing it later
    // before it is used.
    if (undefined)
    {
        ffxResDescription.flags = (FfxResourceFlags)((int)ffxResDescription.flags | FFX_RESOURCE_FLAGS_UNDEFINED);
    }
    resource.state       = backendResource.currentState;
    resource.description = ffxResDescription;

#ifdef _DEBUG
    if (backendResource.resourceName[0] != '\0')
    {
        ffxCopyBoundedString(resource.name, backendResource.resourceName);
    }
#endif

    return resource;
}

// dispose dynamic resources: This should be called at the end of the frame
FfxErrorCode UnregisterResourcesVK(FfxInterface* backendInterface, FfxCommandList commandList, FfxUInt32 effectContextId)
{
    FFX_ASSERT(NULL != backendInterface);
    FFX_ASSERT(nullptr != commandList);
    VkCommandBuffer                   pCmdList       = reinterpret_cast<VkCommandBuffer>(commandList);
    BackendContext_VK*                backendContext = (BackendContext_VK*)(backendInterface->scratchBuffer);
    BackendContext_VK::EffectContext& effectContext  = backendContext->pEffectContexts[effectContextId];

    // Unregister also serves as the abort path for jobs not consumed by ExecuteGpuJobsVK.
    backendContext->gpuJobCount = 0;

    // Walk back all the resources that don't belong to us and reset them to their initial state
    const uint32_t dynamicResourceIndexStart = getDynamicResourcesStartIndex(effectContextId);
    const bool     hadDynamicResources       = effectContext.nextDynamicResource < dynamicResourceIndexStart;
    for (uint32_t resourceIndex = ++effectContext.nextDynamicResource; resourceIndex <= dynamicResourceIndexStart; ++resourceIndex)
    {
        FfxResourceInternal internalResource;
        internalResource.internalIndex = resourceIndex;

        BackendContext_VK::Resource* backendResource = &backendContext->pResources[resourceIndex];

        // Also clear out their srv/uav indices so they are regenerated each frame
        backendResource->uavViewIndex    = -1;
        backendResource->srvViewIndex    = -1;
        backendResource->tensorViewIndex = -1;

        // Add the barrier
        addBarrier(backendContext, pCmdList, &internalResource, backendResource->initialState);
    }

    flushBarriers(backendContext, pCmdList);

    // Dynamic image views remain alive across in-flight submissions and are
    // reclaimed when their frame slot is reused or when the context is destroyed.
    effectContext.nextDynamicResource = dynamicResourceIndexStart;

    if (hadDynamicResources)
    {
        effectContext.frameIndex = (effectContext.frameIndex + 1) % FFX_MAX_QUEUED_FRAMES;
    }

    return FFX_OK;
}

FfxErrorCode registerStaticTextureSrv(BackendContext_VK* backendContext, const FfxResource* inResource, uint32_t index, FfxUInt32 effectContextId)
{
    BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[effectContextId];

    if (effectContext.bindlessTextureSrvHeapSize <= index)
    {
        FFX_ASSERT(false);
        return ffxLogError(FFX_ERROR_INSUFFICIENT_MEMORY, "the texture SRV descriptor index exceeds the bindless heap");
    }

    VkImage vkImage = reinterpret_cast<VkImage>(inResource->resource);

    // Create SRVs and UAVs
    switch (inResource->description.type)
    {
    case FFX_RESOURCE_TYPE_BUFFER:
    {
        FFX_ASSERT_MESSAGE(false, "FFXInterface: Vulkan: Attempting to register a Buffer as a Texture SRV.");
        break;
    }
    case FFX_RESOURCE_TYPE_TEXTURE1D:
    case FFX_RESOURCE_TYPE_TEXTURE2D:
    case FFX_RESOURCE_TYPE_TEXTURE_CUBE:
    case FFX_RESOURCE_TYPE_TEXTURE3D:
    {
        VkImageViewCreateInfo imageViewCreateInfo = {};
        imageViewCreateInfo.sType                 = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        imageViewCreateInfo.pNext                 = nullptr;

        bool requestArrayView = FFX_CONTAINS_FLAG(inResource->description.usage, FFX_RESOURCE_USAGE_ARRAYVIEW);

        FFX_RETURN_ON_ERROR(ffxIsCubeLayerCountValidVK(inResource->description) && ffxIsMipCountValidVK(inResource->description), FFX_ERROR_INVALID_ARGUMENT);
        imageViewCreateInfo.viewType = ffxGetVKImageViewTypeFromResourceDescription(inResource->description, requestArrayView);

        imageViewCreateInfo.image                         = vkImage;
        imageViewCreateInfo.format                        = getVkFormatFromSurfaceFormatAndUsage(inResource->description.format, inResource->description.usage);
        imageViewCreateInfo.components.r                  = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.components.g                  = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.components.b                  = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.components.a                  = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.subresourceRange.aspectMask   = getImageViewAspect(inResource->description.usage);
        imageViewCreateInfo.subresourceRange.baseMipLevel = 0;
        imageViewCreateInfo.subresourceRange.levelCount   = ffxGetEffectiveMipCountVK(inResource->description);
        imageViewCreateInfo.subresourceRange.baseArrayLayer = 0;
        imageViewCreateInfo.subresourceRange.layerCount     = VK_REMAINING_ARRAY_LAYERS;

        uint32_t imageViewIndex = effectContext.bindlessTextureSrvHeapStart + index;

        if (backendContext->pResourceViews[imageViewIndex].imageView)
            VulkanWrapper().vkDestroyImageView(backendContext->device, backendContext->pResourceViews[imageViewIndex].imageView, nullptr);

        if (VulkanWrapper().vkCreateImageView(backendContext->device, &imageViewCreateInfo, NULL, &backendContext->pResourceViews[imageViewIndex].imageView) !=
            VK_SUCCESS)
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateImageView failed for the static texture SRV");
        }

#ifdef _DEBUG
        setVKObjectName(
            backendContext->device, VK_OBJECT_TYPE_IMAGE_VIEW, (uint64_t)backendContext->pResourceViews[imageViewIndex].imageView, inResource->name);
#endif

        VkWriteDescriptorSet  writeDescriptorSet  = {};
        VkDescriptorImageInfo imageDescriptorInfo = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};

        writeDescriptorSet.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSet.dstSet          = effectContext.bindlessTextureSrvDescriptorSet;
        writeDescriptorSet.descriptorCount = 1;
        writeDescriptorSet.descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writeDescriptorSet.pImageInfo      = &imageDescriptorInfo;
        writeDescriptorSet.dstBinding      = 0;
        writeDescriptorSet.dstArrayElement = index;

        imageDescriptorInfo.imageLayout = (inResource->state == FFX_RESOURCE_STATE_DEPTH_STENCIL_READ) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                                                                                       : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        imageDescriptorInfo.imageView = backendContext->pResourceViews[imageViewIndex].imageView;

        VulkanWrapper().vkUpdateDescriptorSets(backendContext->device, 1, &writeDescriptorSet, 0, nullptr);

        return FFX_OK;

        break;
    }
    default:
        break;
    }

    return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "the resource is not a texture");
}

FfxErrorCode registerStaticBufferSrv(BackendContext_VK* backendContext,
                                     const FfxResource* inResource,
                                     uint32_t           offset,
                                     uint32_t           size,
                                     uint32_t           stride,
                                     uint32_t           index,
                                     FfxUInt32          effectContextId)
{
    BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[effectContextId];

    if (effectContext.bindlessBufferSrvHeapSize <= index)
    {
        FFX_ASSERT(false);
        return ffxLogError(FFX_ERROR_INSUFFICIENT_MEMORY, "the buffer SRV descriptor index exceeds the bindless heap");
    }

    if (inResource->description.type == FFX_RESOURCE_TYPE_BUFFER)
    {
        VkBuffer buffer = reinterpret_cast<VkBuffer>(inResource->resource);

        VkWriteDescriptorSet   writeDescriptorSet   = {};
        VkDescriptorBufferInfo bufferDescriptorInfo = {VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};

        writeDescriptorSet.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSet.dstSet          = effectContext.bindlessBufferSrvDescriptorSet;
        writeDescriptorSet.descriptorCount = 1;
        writeDescriptorSet.descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writeDescriptorSet.pBufferInfo     = &bufferDescriptorInfo;
        writeDescriptorSet.dstBinding      = 0;
        writeDescriptorSet.dstArrayElement = index;

        bufferDescriptorInfo.buffer = buffer;
        bufferDescriptorInfo.offset = offset;
        bufferDescriptorInfo.range  = size > 0 ? size : VK_WHOLE_SIZE;

        VulkanWrapper().vkUpdateDescriptorSets(backendContext->device, 1, &writeDescriptorSet, 0, nullptr);

        return FFX_OK;
    }
    else
        FFX_ASSERT_MESSAGE(false, "FFXInterface: Vulkan: Attempting to register a Texture as a Buffer SRV.");

    return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "the resource is not a buffer");
}

FfxErrorCode registerStaticTextureUav(BackendContext_VK* backendContext, const FfxResource* inResource, uint32_t mip, uint32_t index, FfxUInt32 effectContextId)
{
    BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[effectContextId];

    FFX_RETURN_ON_ERROR(ffxCanCreateStorageImageViewVK(inResource->description), FFX_ERROR_INVALID_ARGUMENT);
    if (effectContext.bindlessTextureUavHeapSize <= index)
    {
        FFX_ASSERT(false);
        return ffxLogError(FFX_ERROR_INSUFFICIENT_MEMORY, "the texture UAV descriptor index exceeds the bindless heap");
    }

    VkImage vkImage = reinterpret_cast<VkImage>(inResource->resource);

    // Create SRVs and UAVs
    switch (inResource->description.type)
    {
    case FFX_RESOURCE_TYPE_BUFFER:
    {
        FFX_ASSERT_MESSAGE(false, "FFXInterface: Vulkan: Attempting to register a Buffer as a Texture UAV.");
        break;
    }
    case FFX_RESOURCE_TYPE_TEXTURE1D:
    case FFX_RESOURCE_TYPE_TEXTURE2D:
    case FFX_RESOURCE_TYPE_TEXTURE_CUBE:
    case FFX_RESOURCE_TYPE_TEXTURE3D:
    {
        VkImageViewCreateInfo imageViewCreateInfo = {};
        imageViewCreateInfo.sType                 = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        imageViewCreateInfo.pNext                 = nullptr;

        bool requestArrayView = FFX_CONTAINS_FLAG(inResource->description.usage, FFX_RESOURCE_USAGE_ARRAYVIEW);

        FFX_RETURN_ON_ERROR(ffxIsCubeLayerCountValidVK(inResource->description) && ffxIsMipCountValidVK(inResource->description), FFX_ERROR_INVALID_ARGUMENT);
        FFX_RETURN_ON_ERROR(mip < ffxGetEffectiveMipCountVK(inResource->description), FFX_ERROR_INVALID_ARGUMENT);
        imageViewCreateInfo.viewType = ffxGetVKImageViewTypeFromResourceDescription(inResource->description, requestArrayView);

        imageViewCreateInfo.image  = vkImage;
        imageViewCreateInfo.format = ffxIsSurfaceFormatSRGB(inResource->description.format)
                                         ? ffxGetVKUAVFormatFromSurfaceFormat(inResource->description.format)
                                         : getVkFormatFromSurfaceFormatAndUsage(inResource->description.format, inResource->description.usage);
        imageViewCreateInfo.components.r                    = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.components.g                    = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.components.b                    = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.components.a                    = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.subresourceRange.aspectMask     = getImageViewAspect(inResource->description.usage);
        imageViewCreateInfo.subresourceRange.baseMipLevel   = mip;
        imageViewCreateInfo.subresourceRange.levelCount     = 1;
        imageViewCreateInfo.subresourceRange.baseArrayLayer = 0;
        imageViewCreateInfo.subresourceRange.layerCount     = VK_REMAINING_ARRAY_LAYERS;

        uint32_t imageViewIndex = effectContext.bindlessTextureUavHeapStart + index;

        if (backendContext->pResourceViews[imageViewIndex].imageView)
            VulkanWrapper().vkDestroyImageView(backendContext->device, backendContext->pResourceViews[imageViewIndex].imageView, nullptr);

        if (VulkanWrapper().vkCreateImageView(backendContext->device, &imageViewCreateInfo, NULL, &backendContext->pResourceViews[imageViewIndex].imageView) !=
            VK_SUCCESS)
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateImageView failed for the static texture UAV");
        }

#ifdef _DEBUG
        setVKObjectName(
            backendContext->device, VK_OBJECT_TYPE_IMAGE_VIEW, (uint64_t)backendContext->pResourceViews[imageViewIndex].imageView, inResource->name);
#endif

        VkWriteDescriptorSet  writeDescriptorSet  = {};
        VkDescriptorImageInfo imageDescriptorInfo = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};

        writeDescriptorSet.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSet.dstSet          = effectContext.bindlessTextureUavDescriptorSet;
        writeDescriptorSet.descriptorCount = 1;
        writeDescriptorSet.descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writeDescriptorSet.pImageInfo      = &imageDescriptorInfo;
        writeDescriptorSet.dstBinding      = 0;
        writeDescriptorSet.dstArrayElement = index;

        imageDescriptorInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        imageDescriptorInfo.imageView   = backendContext->pResourceViews[imageViewIndex].imageView;

        VulkanWrapper().vkUpdateDescriptorSets(backendContext->device, 1, &writeDescriptorSet, 0, nullptr);

        return FFX_OK;

        break;
    }
    default:
        break;
    }

    return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "the resource is not a texture");
}

FfxErrorCode registerStaticBufferUav(BackendContext_VK* backendContext,
                                     const FfxResource* inResource,
                                     uint32_t           offset,
                                     uint32_t           size,
                                     uint32_t           stride,
                                     uint32_t           index,
                                     FfxUInt32          effectContextId)
{
    BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[effectContextId];

    if (effectContext.bindlessBufferUavHeapSize <= index)
    {
        FFX_ASSERT(false);
        return ffxLogError(FFX_ERROR_INSUFFICIENT_MEMORY, "the buffer UAV descriptor index exceeds the bindless heap");
    }

    if (inResource->description.type == FFX_RESOURCE_TYPE_BUFFER)
    {
        VkBuffer buffer = reinterpret_cast<VkBuffer>(inResource->resource);

        VkWriteDescriptorSet   writeDescriptorSet   = {};
        VkDescriptorBufferInfo bufferDescriptorInfo = {VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};

        writeDescriptorSet.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSet.dstSet          = effectContext.bindlessBufferUavDescriptorSet;
        writeDescriptorSet.descriptorCount = 1;
        writeDescriptorSet.descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writeDescriptorSet.pBufferInfo     = &bufferDescriptorInfo;
        writeDescriptorSet.dstBinding      = 0;
        writeDescriptorSet.dstArrayElement = index;

        bufferDescriptorInfo.buffer = buffer;
        bufferDescriptorInfo.offset = offset;
        bufferDescriptorInfo.range  = size > 0 ? size : VK_WHOLE_SIZE;

        VulkanWrapper().vkUpdateDescriptorSets(backendContext->device, 1, &writeDescriptorSet, 0, nullptr);

        return FFX_OK;
    }
    else
        FFX_ASSERT_MESSAGE(false, "FFXInterface: Vulkan: Attempting to register a Texture as a Buffer UAV.");

    return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "the resource is not a buffer");
}

FfxErrorCode RegisterStaticResourceVK(FfxInterface* backendInterface, const FfxStaticResourceDescription* desc, FfxUInt32 effectContextId)
{
    FFX_ASSERT(NULL != backendInterface);
    FFX_ASSERT(NULL != desc);

    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    switch (desc->descriptorType)
    {
    case FFX_DESCRIPTOR_TEXTURE_SRV:
        return registerStaticTextureSrv(backendContext, desc->resource, desc->descriptorIndex, effectContextId);
    case FFX_DESCRIPTOR_BUFFER_SRV:
        return registerStaticBufferSrv(
            backendContext, desc->resource, desc->bufferOffset, desc->bufferSize, desc->bufferStride, desc->descriptorIndex, effectContextId);
    case FFX_DESCRIPTOR_TEXTURE_UAV:
        return registerStaticTextureUav(backendContext, desc->resource, desc->textureUavMip, desc->descriptorIndex, effectContextId);
    case FFX_DESCRIPTOR_BUFFER_UAV:
        return registerStaticBufferUav(
            backendContext, desc->resource, desc->bufferOffset, desc->bufferSize, desc->bufferStride, desc->descriptorIndex, effectContextId);
    default:
        return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "the descriptor type is not supported");
    }
}

FfxResourceDescription GetResourceDescriptionVK(FfxInterface* backendInterface, FfxResourceInternal resource)
{
    FFX_ASSERT(NULL != backendInterface);
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    FfxResourceDescription resourceDescription = backendContext->pResources[resource.internalIndex].resourceDescription;
    return resourceDescription;
}

FfxErrorCode StageConstantBufferDataVK(FfxInterface* backendInterface, void* data, FfxUInt32 size, FfxConstantBuffer* constantBuffer)
{
    FFX_ASSERT(NULL != backendInterface);
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    if (data && constantBuffer)
    {
        if ((backendContext->stagingRingBufferBase + FFX_ALIGN_UP(size, 256)) >= FFX_CONSTANT_BUFFER_RING_BUFFER_SIZE)
            backendContext->stagingRingBufferBase = 0;

        uint32_t* dstPtr = (uint32_t*)(backendContext->pStagingRingBuffer + backendContext->stagingRingBufferBase);

        memcpy(dstPtr, data, size);

        constantBuffer->data            = dstPtr;
        constantBuffer->num32BitEntries = size / sizeof(uint32_t);

        backendContext->stagingRingBufferBase += FFX_ALIGN_UP(size, 256);

        return FFX_OK;
    }
    else
        return ffxLogError(FFX_ERROR_INVALID_POINTER, "data and constantBuffer must be provided");
}

VkSamplerAddressMode FfxGetAddressModeVK(const FfxAddressMode& addressMode)
{
    switch (addressMode)
    {
    case FFX_ADDRESS_MODE_WRAP:
        return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case FFX_ADDRESS_MODE_MIRROR:
        return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case FFX_ADDRESS_MODE_CLAMP:
        return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case FFX_ADDRESS_MODE_BORDER:
        return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case FFX_ADDRESS_MODE_MIRROR_ONCE:
        return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    default:
        FFX_ASSERT_MESSAGE(false, "Unsupported addressing mode requested. Please implement");
        return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        break;
    }
}

namespace
{
    struct ShaderSpecialization
    {
        FfxShaderSpecialization                                                       values  = {};
        std::array<VkSpecializationMapEntry, FFX_MAX_SHADER_SPECIALIZATION_CONSTANTS> entries = {};
        VkSpecializationInfo                                                          info    = {};

        ShaderSpecialization()                            = default;
        ShaderSpecialization(const ShaderSpecialization&) = delete;
        ShaderSpecialization& operator=(const ShaderSpecialization&) = delete;
    };

    const VkSpecializationInfo* initializeShaderSpecialization(ShaderSpecialization& specialization, const FfxShaderSpecialization& values)
    {
        specialization.values = values;
        for (uint32_t i = 0; i < values.count; ++i)
        {
            const auto offset         = static_cast<uint32_t>(i * sizeof(FfxShaderSpecializationConstant) + offsetof(FfxShaderSpecializationConstant, value));
            specialization.entries[i] = {values.constants[i].constantId, offset, sizeof(uint32_t)};
        }

        specialization.info.mapEntryCount = values.count;
        specialization.info.pMapEntries   = specialization.entries.data();
        specialization.info.dataSize      = values.count * sizeof(FfxShaderSpecializationConstant);
        specialization.info.pData         = specialization.values.constants;
        return values.count != 0 ? &specialization.info : nullptr;
    }
}  // namespace

FfxErrorCode CreateComputePipelineVK(FfxInterface*                 backendInterface,
                                     FfxEffect                     effect,
                                     FfxPass                       pass,
                                     uint32_t                      permutationOptions,
                                     const FfxPipelineDescription* pipelineDescription,
                                     FfxUInt32                     effectContextId,
                                     FfxPipelineState*             outPipeline)
{
    FFX_ASSERT(NULL != backendInterface);
    FFX_ASSERT(NULL != pipelineDescription);

    BackendContext_VK*                backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    BackendContext_VK::EffectContext& effectContext  = backendContext->pEffectContexts[effectContextId];

    // start by fetching the shader blob
    FfxShaderBlob shaderBlob = {};
    // WON'T WORK WITH FSR3!!
    FFX_VALIDATE(backendInterface->fpGetPermutationBlobByIndex(effect, pass, permutationOptions, &shaderBlob, nullptr, nullptr));
    FFX_ASSERT(shaderBlob.data && shaderBlob.size);

    //////////////////////////////////////////////////////////////////////////
    // One root signature (or pipeline layout) per pipeline
    FFX_ASSERT_MESSAGE(effectContext.nextPipelineLayout < (effectContextId * FFX_MAX_PASS_COUNT) + FFX_MAX_PASS_COUNT,
                       "FFXInterface: Vulkan: Ran out of pipeline layouts. Please increase FFX_MAX_PASS_COUNT");
    BackendContext_VK::PipelineLayout* pPipelineLayout = &backendContext->pPipelineLayouts[effectContext.nextPipelineLayout++];

    // Start by creating samplers
    FFX_ASSERT(pipelineDescription->samplerCount <= FFX_MAX_SAMPLERS);
    const size_t samplerCount = pipelineDescription->samplerCount;
    for (uint32_t currentSamplerIndex = 0; currentSamplerIndex < samplerCount; ++currentSamplerIndex)
    {
        VkSamplerCreateInfo createInfo = {};

        createInfo.maxLod                  = pipelineDescription->samplers[currentSamplerIndex].unnormalizedCoordinates ? 0.f : VK_LOD_CLAMP_NONE;
        createInfo.unnormalizedCoordinates = pipelineDescription->samplers[currentSamplerIndex].unnormalizedCoordinates ? VK_TRUE : VK_FALSE;

        createInfo.sType  = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        createInfo.pNext  = nullptr;
        createInfo.flags  = 0;
        createInfo.minLod = 0.f;

        createInfo.anisotropyEnable = false;
        createInfo.compareEnable    = false;
        createInfo.compareOp        = VK_COMPARE_OP_NEVER;
        createInfo.borderColor      = VK_BORDER_COLOR_INT_TRANSPARENT_BLACK;

        createInfo.addressModeU = FfxGetAddressModeVK(pipelineDescription->samplers[currentSamplerIndex].addressModeU);
        createInfo.addressModeV = FfxGetAddressModeVK(pipelineDescription->samplers[currentSamplerIndex].addressModeV);
        createInfo.addressModeW = FfxGetAddressModeVK(pipelineDescription->samplers[currentSamplerIndex].addressModeW);

        // Set the right filter
        switch (pipelineDescription->samplers[currentSamplerIndex].filter)
        {
        case FFX_FILTER_TYPE_MINMAGMIP_POINT:
            createInfo.minFilter  = VK_FILTER_NEAREST;
            createInfo.magFilter  = VK_FILTER_NEAREST;
            createInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            break;
        case FFX_FILTER_TYPE_MINMAGMIP_LINEAR:
            createInfo.minFilter  = VK_FILTER_LINEAR;
            createInfo.magFilter  = VK_FILTER_LINEAR;
            createInfo.mipmapMode = createInfo.unnormalizedCoordinates ? VK_SAMPLER_MIPMAP_MODE_NEAREST : VK_SAMPLER_MIPMAP_MODE_LINEAR;
            break;
        case FFX_FILTER_TYPE_MINMAGLINEARMIP_POINT:
            createInfo.minFilter  = VK_FILTER_LINEAR;
            createInfo.magFilter  = VK_FILTER_LINEAR;
            createInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            break;

        default:
            FFX_ASSERT_MESSAGE(false, "FFXInterface: Vulkan: Unsupported filter type requested. Please implement");
            break;
        }

        if (VulkanWrapper().vkCreateSampler(backendContext->device, &createInfo, nullptr, &pPipelineLayout->samplers[currentSamplerIndex]) != VK_SUCCESS)
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateSampler failed");
        }
    }

    int32_t staticTextureSrvCount = 0;
    int32_t staticBufferSrvCount  = 0;
    int32_t staticTextureUavCount = 0;
    int32_t staticBufferUavCount  = 0;

    pPipelineLayout->staticTextureSrvSet = -1;
    pPipelineLayout->staticBufferSrvSet  = -1;
    pPipelineLayout->staticTextureUavSet = -1;
    pPipelineLayout->staticBufferUavSet  = -1;

    // Setup descriptor sets
    VkDescriptorSetLayoutBinding layoutBindings[MAX_DESCRIPTOR_SET_LAYOUTS];
    uint32_t                     numLayoutBindings = 0;

    // Support more when needed
    VkShaderStageFlags shaderStageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    // Samplers - just the static ones for now
    for (uint32_t currentSamplerIndex = 0; currentSamplerIndex < samplerCount; ++currentSamplerIndex)
        layoutBindings[numLayoutBindings++] = {
            currentSamplerIndex + SAMPLER_BINDING_SHIFT, VK_DESCRIPTOR_TYPE_SAMPLER, 1, shaderStageFlags, &pPipelineLayout->samplers[currentSamplerIndex]};

    // Texture SRVs
    for (uint32_t srvIndex = 0; srvIndex < shaderBlob.srvTextureCount; ++srvIndex)
    {
        // count static srvs separately.
        if (shaderBlob.boundSRVTextureSpaces[srvIndex] != 0)
        {
            if (staticTextureSrvCount > 0)
                FFX_ASSERT(pPipelineLayout->staticTextureSrvSet != shaderBlob.boundSRVTextureSpaces[srvIndex]);

            staticTextureSrvCount += shaderBlob.boundSRVTextureCounts[srvIndex];
            pPipelineLayout->staticTextureSrvSet = shaderBlob.boundSRVTextureSpaces[srvIndex];
            continue;
        }

        layoutBindings[numLayoutBindings++] = {
            shaderBlob.boundSRVTextures[srvIndex], VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, shaderBlob.boundSRVTextureCounts[srvIndex], shaderStageFlags, nullptr};
    }

    // Buffer SRVs
    for (uint32_t srvIndex = 0; srvIndex < shaderBlob.srvBufferCount; ++srvIndex)
    {
        // count static srvs separately.
        if (shaderBlob.boundSRVBufferSpaces[srvIndex] != 0)
        {
            if (staticBufferSrvCount > 0)
                FFX_ASSERT(pPipelineLayout->staticBufferSrvSet != shaderBlob.boundSRVBufferSpaces[srvIndex]);

            staticBufferSrvCount += shaderBlob.boundSRVBufferCounts[srvIndex];
            pPipelineLayout->staticBufferSrvSet = shaderBlob.boundSRVBufferSpaces[srvIndex];
            continue;
        }

        layoutBindings[numLayoutBindings++] = {
            shaderBlob.boundSRVBuffers[srvIndex], VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, shaderBlob.boundSRVBufferCounts[srvIndex], shaderStageFlags, nullptr};
    }

    // Texture UAVs
    for (uint32_t uavIndex = 0; uavIndex < shaderBlob.uavTextureCount; ++uavIndex)
    {
        // count static uavs separately.
        if (shaderBlob.boundUAVTextureSpaces[uavIndex] != 0)
        {
            if (staticTextureUavCount > 0)
                FFX_ASSERT(pPipelineLayout->staticTextureUavSet != shaderBlob.boundUAVTextureSpaces[uavIndex]);

            staticTextureUavCount += shaderBlob.boundUAVTextureCounts[uavIndex];
            pPipelineLayout->staticTextureUavSet = shaderBlob.boundUAVTextureSpaces[uavIndex];
            continue;
        }

        layoutBindings[numLayoutBindings++] = {
            shaderBlob.boundUAVTextures[uavIndex], VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, shaderBlob.boundUAVTextureCounts[uavIndex], shaderStageFlags, nullptr};
    }

    // Buffer UAVs
    for (uint32_t uavIndex = 0; uavIndex < shaderBlob.uavBufferCount; ++uavIndex)
    {
        // count static uavs separately.
        if (shaderBlob.boundUAVBufferSpaces[uavIndex] != 0)
        {
            if (staticBufferUavCount > 0)
                FFX_ASSERT(pPipelineLayout->staticBufferUavSet != shaderBlob.boundUAVBufferSpaces[uavIndex]);

            staticBufferUavCount += shaderBlob.boundUAVBufferCounts[uavIndex];
            pPipelineLayout->staticBufferUavSet = shaderBlob.boundUAVBufferSpaces[uavIndex];
            continue;
        }

        layoutBindings[numLayoutBindings++] = {
            shaderBlob.boundUAVBuffers[uavIndex], VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, shaderBlob.boundUAVBufferCounts[uavIndex], shaderStageFlags, nullptr};
    }

    // Constant buffers (uniforms)
    for (uint32_t cbIndex = 0; cbIndex < shaderBlob.cbvCount; ++cbIndex)
    {
        layoutBindings[numLayoutBindings++] = {shaderBlob.boundConstantBuffers[cbIndex],
                                               VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                               shaderBlob.boundConstantBufferCounts[cbIndex],
                                               shaderStageFlags,
                                               nullptr};
    }

    // Tensor SRVs
    for (uint32_t tensorIndex = 0; tensorIndex < shaderBlob.srvTensorCount; ++tensorIndex)
    {
        layoutBindings[numLayoutBindings++] = {
            shaderBlob.boundSRVTensors[tensorIndex], VK_DESCRIPTOR_TYPE_TENSOR_ARM, shaderBlob.boundSRVTensorCounts[tensorIndex], shaderStageFlags, nullptr};
    }

    // Tensor UAVs
    for (uint32_t tensorIndex = 0; tensorIndex < shaderBlob.uavTensorCount; ++tensorIndex)
    {
        layoutBindings[numLayoutBindings++] = {
            shaderBlob.boundUAVTensors[tensorIndex], VK_DESCRIPTOR_TYPE_TENSOR_ARM, shaderBlob.boundUAVTensorCounts[tensorIndex], shaderStageFlags, nullptr};
    }

    // Create the descriptor layout
    VkDescriptorSetLayoutCreateInfo layoutInfo = {};
    layoutInfo.sType                           = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount                    = numLayoutBindings;
    layoutInfo.pBindings                       = layoutBindings;

    if (VulkanWrapper().vkCreateDescriptorSetLayout(backendContext->device, &layoutInfo, nullptr, &pPipelineLayout->descriptorSetLayout) != VK_SUCCESS)
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateDescriptorSetLayout failed for the compute pipeline");
    }

    // allocate descriptor sets
    pPipelineLayout->descriptorSetIndex = 0;
    for (uint32_t i = 0; i < (FFX_MAX_QUEUED_FRAMES * MAX_PIPELINE_USAGE_PER_FRAME); i++)
    {
        VkDescriptorSetAllocateInfo allocateInfo = {};
        allocateInfo.sType                       = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocateInfo.descriptorPool              = backendContext->descriptorPool;
        allocateInfo.descriptorSetCount          = 1;
        allocateInfo.pSetLayouts                 = &pPipelineLayout->descriptorSetLayout;

        if (VulkanWrapper().vkAllocateDescriptorSets(backendContext->device, &allocateInfo, &pPipelineLayout->descriptorSets[i]) != VK_SUCCESS)
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkAllocateDescriptorSets failed for the compute pipeline");
        }
    }

    uint32_t setCount = 0;

    VkDescriptorSetLayout layouts[5];

    layouts[setCount++] = pPipelineLayout->descriptorSetLayout;

    if (staticTextureSrvCount > 0)
    {
        layouts[pPipelineLayout->staticTextureSrvSet] = effectContext.bindlessTextureSrvDescriptorSetLayout;
        setCount++;
    }

    if (staticBufferSrvCount > 0)
    {
        layouts[pPipelineLayout->staticBufferSrvSet] = effectContext.bindlessBufferSrvDescriptorSetLayout;
        setCount++;
    }

    if (staticTextureUavCount > 0)
    {
        layouts[pPipelineLayout->staticTextureUavSet] = effectContext.bindlessTextureUavDescriptorSetLayout;
        setCount++;
    }

    if (staticBufferUavCount > 0)
    {
        layouts[pPipelineLayout->staticBufferUavSet] = effectContext.bindlessBufferUavDescriptorSetLayout;
        setCount++;
    }

    // create the pipeline layout
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
    pipelineLayoutInfo.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount         = setCount;
    pipelineLayoutInfo.pSetLayouts            = layouts;
    pipelineLayoutInfo.pushConstantRangeCount = 0;
    pipelineLayoutInfo.pPushConstantRanges    = nullptr;

    if (VulkanWrapper().vkCreatePipelineLayout(backendContext->device, &pipelineLayoutInfo, nullptr, &pPipelineLayout->pipelineLayout) != VK_SUCCESS)
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreatePipelineLayout failed for the compute pipeline");
    }

    // set the root signature to pipeline
    outPipeline->rootSignature = reinterpret_cast<FfxRootSignature>(pPipelineLayout);

    // Only set the command signature if this is setup as an indirect workload
    if (pipelineDescription->indirectWorkload)
    {
        // Only need the stride ahead of time in Vulkan
        outPipeline->cmdSignature = reinterpret_cast<FfxCommandSignature>(sizeof(VkDispatchIndirectCommand));
    }
    else
    {
        outPipeline->cmdSignature = nullptr;
    }

    uint32_t flattenedSrvTextureCount = 0;

    for (uint32_t srvIndex = 0; srvIndex < shaderBlob.srvTextureCount; ++srvIndex)
    {
        uint32_t slotIndex = shaderBlob.boundSRVTextures[srvIndex];
        uint32_t bindCount = shaderBlob.boundSRVTextureCounts[srvIndex];

        for (uint32_t arrayIndex = 0; arrayIndex < bindCount; arrayIndex++)
        {
            uint32_t bindingIndex = flattenedSrvTextureCount++;

            outPipeline->srvTextureBindings[bindingIndex].slotIndex  = slotIndex;
            outPipeline->srvTextureBindings[bindingIndex].arrayIndex = arrayIndex;
            ffxCopyBoundedString(outPipeline->srvTextureBindings[bindingIndex].name, shaderBlob.boundSRVTextureNames[srvIndex]);
        }
    }

    outPipeline->srvTextureCount = flattenedSrvTextureCount;
    FFX_ASSERT(outPipeline->srvTextureCount < FFX_MAX_NUM_SRVS);

    uint32_t flattenedUavTextureCount = 0;

    for (uint32_t uavIndex = 0; uavIndex < shaderBlob.uavTextureCount; ++uavIndex)
    {
        uint32_t slotIndex = shaderBlob.boundUAVTextures[uavIndex];
        uint32_t bindCount = shaderBlob.boundUAVTextureCounts[uavIndex];

        for (uint32_t arrayIndex = 0; arrayIndex < bindCount; arrayIndex++)
        {
            uint32_t bindingIndex = flattenedUavTextureCount++;

            outPipeline->uavTextureBindings[bindingIndex].slotIndex  = slotIndex;
            outPipeline->uavTextureBindings[bindingIndex].arrayIndex = arrayIndex;
            ffxCopyBoundedString(outPipeline->uavTextureBindings[bindingIndex].name, shaderBlob.boundUAVTextureNames[uavIndex]);
        }
    }

    outPipeline->uavTextureCount = flattenedUavTextureCount;
    FFX_ASSERT(outPipeline->uavTextureCount < FFX_MAX_NUM_UAVS);

    uint32_t flattenedSrvBufferCount = 0;

    for (uint32_t srvIndex = 0; srvIndex < shaderBlob.srvBufferCount; ++srvIndex)
    {
        uint32_t slotIndex  = shaderBlob.boundSRVBuffers[srvIndex];
        uint32_t spaceIndex = shaderBlob.boundSRVBufferSpaces[srvIndex];
        uint32_t bindCount  = shaderBlob.boundSRVBufferCounts[srvIndex];

        // Skip static resources
        if (spaceIndex == 1)
            continue;

        for (uint32_t arrayIndex = 0; arrayIndex < bindCount; arrayIndex++)
        {
            uint32_t bindingIndex = flattenedSrvBufferCount++;

            outPipeline->srvBufferBindings[bindingIndex].slotIndex  = slotIndex;
            outPipeline->srvBufferBindings[bindingIndex].arrayIndex = arrayIndex;
            ffxCopyBoundedString(outPipeline->srvBufferBindings[bindingIndex].name, shaderBlob.boundSRVBufferNames[srvIndex]);
        }
    }

    outPipeline->srvBufferCount = flattenedSrvBufferCount;
    FFX_ASSERT(outPipeline->srvBufferCount < FFX_MAX_NUM_SRVS);

    uint32_t flattenedUavBufferCount = 0;

    for (uint32_t uavIndex = 0; uavIndex < shaderBlob.uavBufferCount; ++uavIndex)
    {
        uint32_t slotIndex = shaderBlob.boundUAVBuffers[uavIndex];
        uint32_t bindCount = shaderBlob.boundUAVBufferCounts[uavIndex];

        for (uint32_t arrayIndex = 0; arrayIndex < bindCount; arrayIndex++)
        {
            uint32_t bindingIndex = flattenedUavBufferCount++;

            outPipeline->uavBufferBindings[bindingIndex].slotIndex  = slotIndex;
            outPipeline->uavBufferBindings[bindingIndex].arrayIndex = arrayIndex;
            ffxCopyBoundedString(outPipeline->uavBufferBindings[bindingIndex].name, shaderBlob.boundUAVBufferNames[uavIndex]);
        }
    }

    outPipeline->uavBufferCount = flattenedUavBufferCount;
    FFX_ASSERT(outPipeline->uavBufferCount < FFX_MAX_NUM_UAVS);

    {
        uint32_t flattenedSrvTensorCount = 0;

        for (uint32_t tensorIndex = 0; tensorIndex < shaderBlob.srvTensorCount; ++tensorIndex)
        {
            uint32_t slotIndex = shaderBlob.boundSRVTensors[tensorIndex];
            uint32_t bindCount = shaderBlob.boundSRVTensorCounts[tensorIndex];

            for (uint32_t arrayIndex = 0; arrayIndex < bindCount; arrayIndex++)
            {
                uint32_t bindingIndex = flattenedSrvTensorCount++;

                outPipeline->srvTensorBindings[bindingIndex].slotIndex  = slotIndex;
                outPipeline->srvTensorBindings[bindingIndex].arrayIndex = arrayIndex;
                ffxCopyBoundedString(outPipeline->srvTensorBindings[bindingIndex].name, shaderBlob.boundSRVTensorNames[tensorIndex]);
            }
        }

        outPipeline->srvTensorCount = flattenedSrvTensorCount;
        FFX_ASSERT(outPipeline->srvTensorCount < FFX_MAX_NUM_TENSORS);
    }

    {
        uint32_t flattenedUavTensorCount = 0;

        for (uint32_t tensorIndex = 0; tensorIndex < shaderBlob.uavTensorCount; ++tensorIndex)
        {
            uint32_t slotIndex = shaderBlob.boundUAVTensors[tensorIndex];
            uint32_t bindCount = shaderBlob.boundUAVTensorCounts[tensorIndex];

            for (uint32_t arrayIndex = 0; arrayIndex < bindCount; arrayIndex++)
            {
                uint32_t bindingIndex = flattenedUavTensorCount++;

                outPipeline->uavTensorBindings[bindingIndex].slotIndex  = slotIndex;
                outPipeline->uavTensorBindings[bindingIndex].arrayIndex = arrayIndex;
                ffxCopyBoundedString(outPipeline->uavTensorBindings[bindingIndex].name, shaderBlob.boundUAVTensorNames[tensorIndex]);
            }
        }

        outPipeline->uavTensorCount = flattenedUavTensorCount;
        FFX_ASSERT(outPipeline->uavTensorCount < FFX_MAX_NUM_TENSORS);
    }

    for (uint32_t cbIndex = 0; cbIndex < shaderBlob.cbvCount; ++cbIndex)
    {
        outPipeline->constantBufferBindings[cbIndex].slotIndex  = shaderBlob.boundConstantBuffers[cbIndex];
        outPipeline->constantBufferBindings[cbIndex].arrayIndex = 1;
        ffxCopyBoundedString(outPipeline->constantBufferBindings[cbIndex].name, shaderBlob.boundConstantBufferNames[cbIndex]);
    }

    outPipeline->constCount = shaderBlob.cbvCount;
    FFX_ASSERT(outPipeline->constCount < FFX_MAX_NUM_CONST_BUFFERS);

    outPipeline->staticTextureSrvCount = staticTextureSrvCount;
    FFX_ASSERT(outPipeline->staticTextureSrvCount <= effectContext.bindlessTextureSrvHeapSize);

    outPipeline->staticBufferSrvCount = staticBufferSrvCount;
    FFX_ASSERT(outPipeline->staticBufferSrvCount <= effectContext.bindlessBufferSrvHeapSize);

    outPipeline->staticTextureUavCount = staticTextureUavCount;
    FFX_ASSERT(outPipeline->staticTextureUavCount <= effectContext.bindlessTextureUavHeapSize);

    outPipeline->staticBufferUavCount = staticBufferUavCount;
    FFX_ASSERT(outPipeline->staticBufferUavCount <= effectContext.bindlessBufferUavHeapSize);

    // Todo when needed
    //outPipeline->samplerCount      = shaderBlob.samplerCount;
    //outPipeline->rtAccelStructCount= shaderBlob.rtAccelStructCount;

    //////////////////////////////////////////////////////////////////////////
    // pipeline creation
    FfxDeviceCapabilities capabilities;
    FFX_VALIDATE(backendInterface->fpGetDeviceCapabilities(backendInterface, &capabilities));
    FFX_ASSERT(backendInterface->devCapInitialized);

    // shader module
    VkShaderModule           shaderModule           = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo shaderModuleCreateInfo = {};
    shaderModuleCreateInfo.sType                    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    shaderModuleCreateInfo.pCode                    = (uint32_t*)shaderBlob.data;
    shaderModuleCreateInfo.codeSize                 = shaderBlob.size;

    const VkResult shaderModuleResult = VulkanWrapper().vkCreateShaderModule(backendContext->device, &shaderModuleCreateInfo, nullptr, &shaderModule);
    if (shaderModuleResult != VK_SUCCESS)
    {
        PrintBackendError(backendInterface, "vkCreateShaderModule (compute shader)", shaderModuleResult);
        return FFX_ERROR_BACKEND_API_ERROR;
    }

    // fill out shader stage create info
    VkPipelineShaderStageCreateInfo shaderStageCreateInfo = {};
    shaderStageCreateInfo.sType                           = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shaderStageCreateInfo.stage                           = VK_SHADER_STAGE_COMPUTE_BIT;
    shaderStageCreateInfo.pName                           = "main";
    shaderStageCreateInfo.module                          = shaderModule;

    ShaderSpecialization specialization;
    shaderStageCreateInfo.pSpecializationInfo = initializeShaderSpecialization(specialization, ffxGetShaderSpecialization(effect, permutationOptions));

    // check if wave64 is requested
    bool isWave64 = false;
    ffxIsWave64(effect, permutationOptions, isWave64);
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT subgroupSizeCreateInfo = {};
    if (isWave64 && (capabilities.waveLaneCountMin <= 64 && capabilities.waveLaneCountMax >= 64))
    {
        subgroupSizeCreateInfo.sType                = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT;
        subgroupSizeCreateInfo.requiredSubgroupSize = 64;
        shaderStageCreateInfo.pNext                 = &subgroupSizeCreateInfo;
    }

    // create the compute pipeline
    VkComputePipelineCreateInfo pipelineCreateInfo = {};
    pipelineCreateInfo.sType                       = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pipelineCreateInfo.stage                       = shaderStageCreateInfo;
    pipelineCreateInfo.layout                      = pPipelineLayout->pipelineLayout;

    VkPipeline     computePipeline = VK_NULL_HANDLE;
    const VkResult result = VulkanWrapper().vkCreateComputePipelines(backendContext->device, nullptr, 1, &pipelineCreateInfo, nullptr, &computePipeline);
    if (result != VK_SUCCESS)
    {
        PrintBackendError(backendInterface, "vkCreateComputePipelines", result);
        VulkanWrapper().vkDestroyShaderModule(backendContext->device, shaderModule, nullptr);
        return FFX_ERROR_BACKEND_API_ERROR;
    }

    // done with shader module, so clean up
    VulkanWrapper().vkDestroyShaderModule(backendContext->device, shaderModule, nullptr);

    // set the pipeline
    outPipeline->pipeline = reinterpret_cast<FfxPipeline>(computePipeline);

    // Setup the pipeline name
    ffxCopyBoundedString(outPipeline->name, pipelineDescription->name);

    return FFX_OK;
}

FfxErrorCode CreateGraphicsPipelineVK(FfxInterface*                 backendInterface,
                                      FfxEffect                     effect,
                                      FfxPass                       pass,
                                      uint32_t                      permutationOptions,
                                      const FfxPipelineDescription* pipelineDescription,
                                      FfxUInt32                     effectContextId,
                                      FfxPipelineState*             outPipeline)
{
    FFX_RETURN_ON_ERROR(backendInterface && pipelineDescription, FFX_ERROR_INVALID_POINTER);

    BackendContext_VK*                backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    BackendContext_VK::EffectContext& effectContext  = backendContext->pEffectContexts[effectContextId];

    // Packed LINEAR uses hardware filtering; PQ decodes individual texels before interpolation.
    const FfxShaderSpecialization specialization  = ffxGetShaderSpecialization(effect, permutationOptions);
    const bool                    linearFiltering = effect == ARM_EFFECT_FRAMEINTERPOLATION &&
                                 std::none_of(specialization.constants, specialization.constants + specialization.count, [](const auto& constant) {
                                     return constant.constantId == FFX_FI_SPEC_ID_HDR_PQ_ENABLED && constant.value != 0;
                                 });
    FFX_VALIDATE(validatePacked10FormatUsageVK(
        backendContext, pipelineDescription->backbufferFormat, FFX_RESOURCE_USAGE_RENDERTARGET, VK_IMAGE_TILING_OPTIMAL, linearFiltering));

    // start by fetching the shader blob
    FfxShaderBlob shaderBlob     = {};
    FfxShaderBlob vertShaderBlob = {};

    FFX_VALIDATE(backendInterface->fpGetPermutationBlobByIndex(effect, pass, permutationOptions, &shaderBlob, &vertShaderBlob, nullptr));
    FFX_ASSERT(shaderBlob.data && shaderBlob.size);
    FFX_ASSERT(vertShaderBlob.data && vertShaderBlob.size);

    //////////////////////////////////////////////////////////////////////////
    // One root signature (or pipeline layout) per pipeline
    FFX_ASSERT_MESSAGE(effectContext.nextPipelineLayout < (effectContextId * FFX_MAX_PASS_COUNT) + FFX_MAX_PASS_COUNT,
                       "FFXInterface: Vulkan: Ran out of pipeline layouts. Please increase FFX_MAX_PASS_COUNT");
    BackendContext_VK::PipelineLayout* pPipelineLayout = &backendContext->pPipelineLayouts[effectContext.nextPipelineLayout++];
    pPipelineLayout->specializationEffect              = effect;
    pPipelineLayout->specializationOptions             = permutationOptions;

    // Start by creating samplers
    FFX_ASSERT(pipelineDescription->samplerCount <= FFX_MAX_SAMPLERS);
    const size_t samplerCount = pipelineDescription->samplerCount;
    for (uint32_t currentSamplerIndex = 0; currentSamplerIndex < samplerCount; ++currentSamplerIndex)
    {
        VkSamplerCreateInfo createInfo = {};

        createInfo.maxLod                  = pipelineDescription->samplers[currentSamplerIndex].unnormalizedCoordinates ? 0.f : VK_LOD_CLAMP_NONE;
        createInfo.unnormalizedCoordinates = pipelineDescription->samplers[currentSamplerIndex].unnormalizedCoordinates ? VK_TRUE : VK_FALSE;

        createInfo.sType            = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        createInfo.pNext            = nullptr;
        createInfo.flags            = 0;
        createInfo.minLod           = 0.f;
        createInfo.anisotropyEnable = false;
        createInfo.compareEnable    = false;
        createInfo.compareOp        = VK_COMPARE_OP_NEVER;
        createInfo.borderColor      = VK_BORDER_COLOR_INT_TRANSPARENT_BLACK;
        createInfo.addressModeU     = FfxGetAddressModeVK(pipelineDescription->samplers[currentSamplerIndex].addressModeU);
        createInfo.addressModeV     = FfxGetAddressModeVK(pipelineDescription->samplers[currentSamplerIndex].addressModeV);
        createInfo.addressModeW     = FfxGetAddressModeVK(pipelineDescription->samplers[currentSamplerIndex].addressModeW);

        // Set the right filter
        switch (pipelineDescription->samplers[currentSamplerIndex].filter)
        {
        case FFX_FILTER_TYPE_MINMAGMIP_POINT:
            createInfo.minFilter  = VK_FILTER_NEAREST;
            createInfo.magFilter  = VK_FILTER_NEAREST;
            createInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            break;
        case FFX_FILTER_TYPE_MINMAGMIP_LINEAR:
            createInfo.minFilter  = VK_FILTER_LINEAR;
            createInfo.magFilter  = VK_FILTER_LINEAR;
            createInfo.mipmapMode = createInfo.unnormalizedCoordinates ? VK_SAMPLER_MIPMAP_MODE_NEAREST : VK_SAMPLER_MIPMAP_MODE_LINEAR;
            break;
        case FFX_FILTER_TYPE_MINMAGLINEARMIP_POINT:
            createInfo.minFilter  = VK_FILTER_LINEAR;
            createInfo.magFilter  = VK_FILTER_LINEAR;
            createInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            break;

        default:
            FFX_ASSERT_MESSAGE(false, "FFXInterface: Vulkan: Unsupported filter type requested. Please implement");
            break;
        }

        if (VulkanWrapper().vkCreateSampler(backendContext->device, &createInfo, nullptr, &pPipelineLayout->samplers[currentSamplerIndex]) != VK_SUCCESS)
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateSampler failed");
        }
    }

    int32_t staticTextureSrvCount = 0;
    int32_t staticBufferSrvCount  = 0;
    int32_t staticTextureUavCount = 0;
    int32_t staticBufferUavCount  = 0;

    pPipelineLayout->staticTextureSrvSet = -1;
    pPipelineLayout->staticBufferSrvSet  = -1;
    pPipelineLayout->staticTextureUavSet = -1;
    pPipelineLayout->staticBufferUavSet  = -1;

    // Setup descriptor sets
    VkDescriptorSetLayoutBinding layoutBindings[MAX_DESCRIPTOR_SET_LAYOUTS];
    uint32_t                     numLayoutBindings = 0;

    // Support more when needed
    VkShaderStageFlags shaderStageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

    // Samplers - just the static ones for now
    for (uint32_t currentSamplerIndex = 0; currentSamplerIndex < samplerCount; ++currentSamplerIndex)
        layoutBindings[numLayoutBindings++] = {
            currentSamplerIndex + SAMPLER_BINDING_SHIFT, VK_DESCRIPTOR_TYPE_SAMPLER, 1, shaderStageFlags, &pPipelineLayout->samplers[currentSamplerIndex]};

    // Texture SRVs
    for (uint32_t srvIndex = 0; srvIndex < shaderBlob.srvTextureCount; ++srvIndex)
    {
        // count static srvs separately.
        if (shaderBlob.boundSRVTextureSpaces[srvIndex] != 0)
        {
            if (staticTextureSrvCount > 0)
                FFX_ASSERT(pPipelineLayout->staticTextureSrvSet != shaderBlob.boundSRVTextureSpaces[srvIndex]);

            staticTextureSrvCount += shaderBlob.boundSRVTextureCounts[srvIndex];
            pPipelineLayout->staticTextureSrvSet = shaderBlob.boundSRVTextureSpaces[srvIndex];
            continue;
        }

        layoutBindings[numLayoutBindings++] = {
            shaderBlob.boundSRVTextures[srvIndex], VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, shaderBlob.boundSRVTextureCounts[srvIndex], shaderStageFlags, nullptr};
    }

    // Buffer SRVs
    for (uint32_t srvIndex = 0; srvIndex < shaderBlob.srvBufferCount; ++srvIndex)
    {
        // count static srvs separately.
        if (shaderBlob.boundSRVBufferSpaces[srvIndex] != 0)
        {
            if (staticBufferSrvCount > 0)
                FFX_ASSERT(pPipelineLayout->staticBufferSrvSet != shaderBlob.boundSRVBufferSpaces[srvIndex]);

            staticBufferSrvCount += shaderBlob.boundSRVBufferCounts[srvIndex];
            pPipelineLayout->staticBufferSrvSet = shaderBlob.boundSRVBufferSpaces[srvIndex];
            continue;
        }

        layoutBindings[numLayoutBindings++] = {
            shaderBlob.boundSRVBuffers[srvIndex], VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, shaderBlob.boundSRVBufferCounts[srvIndex], shaderStageFlags, nullptr};
    }

    // Texture UAVs
    for (uint32_t uavIndex = 0; uavIndex < shaderBlob.uavTextureCount; ++uavIndex)
    {
        // count static uavs separately.
        if (shaderBlob.boundUAVTextureSpaces[uavIndex] != 0)
        {
            if (staticTextureUavCount > 0)
                FFX_ASSERT(pPipelineLayout->staticTextureUavSet != shaderBlob.boundUAVTextureSpaces[uavIndex]);

            staticTextureUavCount += shaderBlob.boundUAVTextureCounts[uavIndex];
            pPipelineLayout->staticTextureUavSet = shaderBlob.boundUAVTextureSpaces[uavIndex];
            continue;
        }

        layoutBindings[numLayoutBindings++] = {
            shaderBlob.boundUAVTextures[uavIndex], VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, shaderBlob.boundUAVTextureCounts[uavIndex], shaderStageFlags, nullptr};
    }

    // Buffer UAVs
    for (uint32_t uavIndex = 0; uavIndex < shaderBlob.uavBufferCount; ++uavIndex)
    {
        // count static uavs separately.
        if (shaderBlob.boundUAVBufferSpaces[uavIndex] != 0)
        {
            if (staticBufferUavCount > 0)
                FFX_ASSERT(pPipelineLayout->staticBufferUavSet != shaderBlob.boundUAVBufferSpaces[uavIndex]);

            staticBufferUavCount += shaderBlob.boundUAVBufferCounts[uavIndex];
            pPipelineLayout->staticBufferUavSet = shaderBlob.boundUAVBufferSpaces[uavIndex];
            continue;
        }

        layoutBindings[numLayoutBindings++] = {
            shaderBlob.boundUAVBuffers[uavIndex], VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, shaderBlob.boundUAVBufferCounts[uavIndex], shaderStageFlags, nullptr};
    }

    // Tensor SRVs
    for (uint32_t tensorIndex = 0; tensorIndex < shaderBlob.srvTensorCount; ++tensorIndex)
    {
        layoutBindings[numLayoutBindings++] = {
            shaderBlob.boundSRVTensors[tensorIndex], VK_DESCRIPTOR_TYPE_TENSOR_ARM, shaderBlob.boundSRVTensorCounts[tensorIndex], shaderStageFlags, nullptr};
    }

    // Tensor UAVs
    for (uint32_t tensorIndex = 0; tensorIndex < shaderBlob.uavTensorCount; ++tensorIndex)
    {
        layoutBindings[numLayoutBindings++] = {
            shaderBlob.boundUAVTensors[tensorIndex], VK_DESCRIPTOR_TYPE_TENSOR_ARM, shaderBlob.boundUAVTensorCounts[tensorIndex], shaderStageFlags, nullptr};
    }

    // Constant buffers (uniforms)
    for (uint32_t cbIndex = 0; cbIndex < shaderBlob.cbvCount; ++cbIndex)
    {
        layoutBindings[numLayoutBindings++] = {shaderBlob.boundConstantBuffers[cbIndex],
                                               VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                               shaderBlob.boundConstantBufferCounts[cbIndex],
                                               shaderStageFlags,
                                               nullptr};
    }

    // Create the descriptor layout
    VkDescriptorSetLayoutCreateInfo layoutInfo = {};
    layoutInfo.sType                           = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount                    = numLayoutBindings;
    layoutInfo.pBindings                       = layoutBindings;

    if (VulkanWrapper().vkCreateDescriptorSetLayout(backendContext->device, &layoutInfo, nullptr, &pPipelineLayout->descriptorSetLayout) != VK_SUCCESS)
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateDescriptorSetLayout failed for the graphics pipeline");
    }

    // allocate descriptor sets
    pPipelineLayout->descriptorSetIndex = 0;
    for (uint32_t i = 0; i < (FFX_MAX_QUEUED_FRAMES * MAX_PIPELINE_USAGE_PER_FRAME); i++)
    {
        VkDescriptorSetAllocateInfo allocateInfo = {};
        allocateInfo.sType                       = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocateInfo.descriptorPool              = backendContext->descriptorPool;
        allocateInfo.descriptorSetCount          = 1;
        allocateInfo.pSetLayouts                 = &pPipelineLayout->descriptorSetLayout;

        if (VulkanWrapper().vkAllocateDescriptorSets(backendContext->device, &allocateInfo, &pPipelineLayout->descriptorSets[i]) != VK_SUCCESS)
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkAllocateDescriptorSets failed for the graphics pipeline");
        }
    }

    uint32_t setCount = 0;

    VkDescriptorSetLayout layouts[5];

    layouts[setCount++] = pPipelineLayout->descriptorSetLayout;

    if (staticTextureSrvCount > 0)
    {
        layouts[pPipelineLayout->staticTextureSrvSet] = effectContext.bindlessTextureSrvDescriptorSetLayout;
        setCount++;
    }

    if (staticBufferSrvCount > 0)
    {
        layouts[pPipelineLayout->staticBufferSrvSet] = effectContext.bindlessBufferSrvDescriptorSetLayout;
        setCount++;
    }

    if (staticTextureUavCount > 0)
    {
        layouts[pPipelineLayout->staticTextureUavSet] = effectContext.bindlessTextureUavDescriptorSetLayout;
        setCount++;
    }

    if (staticBufferUavCount > 0)
    {
        layouts[pPipelineLayout->staticBufferUavSet] = effectContext.bindlessBufferUavDescriptorSetLayout;
        setCount++;
    }

    // create the pipeline layout
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
    pipelineLayoutInfo.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount         = setCount;
    pipelineLayoutInfo.pSetLayouts            = layouts;
    pipelineLayoutInfo.pushConstantRangeCount = 0;
    pipelineLayoutInfo.pPushConstantRanges    = nullptr;

    if (VulkanWrapper().vkCreatePipelineLayout(backendContext->device, &pipelineLayoutInfo, nullptr, &pPipelineLayout->pipelineLayout) != VK_SUCCESS)
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreatePipelineLayout failed for the graphics pipeline");
    }

    // set the root signature to pipeline
    outPipeline->rootSignature = reinterpret_cast<FfxRootSignature>(pPipelineLayout);
    // Make sure textures are explicitly set to 0, as optical flow pipelines and generic data graph pipelines share the execute functions
    outPipeline->uavTextureCount = 0;
    outPipeline->srvTextureCount = 0;
    outPipeline->rtCount         = 0;

    // Only set the command signature if this is setup as an indirect workload
    if (pipelineDescription->indirectWorkload)
    {
        // Only need the stride ahead of time in Vulkan
        outPipeline->cmdSignature = reinterpret_cast<FfxCommandSignature>(sizeof(VkDispatchIndirectCommand));
    }
    else
    {
        outPipeline->cmdSignature = nullptr;
    }

    uint32_t flattenedSrvTextureCount = 0;

    for (uint32_t srvIndex = 0; srvIndex < shaderBlob.srvTextureCount; ++srvIndex)
    {
        uint32_t slotIndex = shaderBlob.boundSRVTextures[srvIndex];
        uint32_t bindCount = shaderBlob.boundSRVTextureCounts[srvIndex];

        for (uint32_t arrayIndex = 0; arrayIndex < bindCount; arrayIndex++)
        {
            uint32_t bindingIndex = flattenedSrvTextureCount++;

            outPipeline->srvTextureBindings[bindingIndex].slotIndex  = slotIndex;
            outPipeline->srvTextureBindings[bindingIndex].arrayIndex = arrayIndex;
            ffxCopyBoundedString(outPipeline->srvTextureBindings[bindingIndex].name, shaderBlob.boundSRVTextureNames[srvIndex]);
        }
    }

    outPipeline->srvTextureCount = flattenedSrvTextureCount;
    FFX_ASSERT(outPipeline->srvTextureCount < FFX_MAX_NUM_SRVS);

    uint32_t flattenedUavTextureCount = 0;

    for (uint32_t uavIndex = 0; uavIndex < shaderBlob.uavTextureCount; ++uavIndex)
    {
        uint32_t slotIndex = shaderBlob.boundUAVTextures[uavIndex];
        uint32_t bindCount = shaderBlob.boundUAVTextureCounts[uavIndex];

        for (uint32_t arrayIndex = 0; arrayIndex < bindCount; arrayIndex++)
        {
            uint32_t bindingIndex = flattenedUavTextureCount++;

            outPipeline->uavTextureBindings[bindingIndex].slotIndex  = slotIndex;
            outPipeline->uavTextureBindings[bindingIndex].arrayIndex = arrayIndex;
            ffxCopyBoundedString(outPipeline->uavTextureBindings[bindingIndex].name, shaderBlob.boundUAVTextureNames[uavIndex]);
        }
    }

    outPipeline->uavTextureCount = flattenedUavTextureCount;
    FFX_ASSERT(outPipeline->uavTextureCount < FFX_MAX_NUM_UAVS);

    uint32_t flattenedRtTextureCount = 0;

    for (uint32_t rtIndex = 0; rtIndex < shaderBlob.rtTextureCount; ++rtIndex)
    {
        uint32_t slotIndex = shaderBlob.boundRTTextures[rtIndex];
        uint32_t bindCount = shaderBlob.boundRTTextureCounts[rtIndex];

        for (uint32_t arrayIndex = 0; arrayIndex < bindCount; arrayIndex++)
        {
            uint32_t bindingIndex = flattenedRtTextureCount++;

            outPipeline->rtBindings[bindingIndex].slotIndex  = slotIndex;
            outPipeline->rtBindings[bindingIndex].arrayIndex = arrayIndex;
            ffxCopyBoundedString(outPipeline->rtBindings[bindingIndex].name, shaderBlob.boundRTTextureNames[rtIndex]);
        }
    }

    outPipeline->rtCount = flattenedRtTextureCount;
    FFX_ASSERT(outPipeline->rtCount < FFX_MAX_NUM_RTS);
    std::sort(outPipeline->rtBindings, outPipeline->rtBindings + outPipeline->rtCount, [](const FfxResourceBinding& a, const FfxResourceBinding& b) {
        return a.slotIndex + a.arrayIndex < b.slotIndex + b.arrayIndex;
    });
    for (uint32_t i = 0; i < outPipeline->rtCount; ++i)
    {
        if (outPipeline->rtBindings[i].slotIndex + outPipeline->rtBindings[i].arrayIndex != i)
        {
            PrintMessage(backendInterface, FFX_MESSAGE_TYPE_ERROR, "Fragment output attachment locations must be contiguous.");
            return FFX_ERROR_INVALID_ARGUMENT;
        }
    }

    uint32_t flattenedSrvBufferCount = 0;

    for (uint32_t srvIndex = 0; srvIndex < shaderBlob.srvBufferCount; ++srvIndex)
    {
        uint32_t slotIndex  = shaderBlob.boundSRVBuffers[srvIndex];
        uint32_t spaceIndex = shaderBlob.boundSRVBufferSpaces[srvIndex];
        uint32_t bindCount  = shaderBlob.boundSRVBufferCounts[srvIndex];

        // Skip static resources
        if (spaceIndex == 1)
            continue;

        for (uint32_t arrayIndex = 0; arrayIndex < bindCount; arrayIndex++)
        {
            uint32_t bindingIndex = flattenedSrvBufferCount++;

            outPipeline->srvBufferBindings[bindingIndex].slotIndex  = slotIndex;
            outPipeline->srvBufferBindings[bindingIndex].arrayIndex = arrayIndex;
            ffxCopyBoundedString(outPipeline->srvBufferBindings[bindingIndex].name, shaderBlob.boundSRVBufferNames[srvIndex]);
        }
    }

    outPipeline->srvBufferCount = flattenedSrvBufferCount;
    FFX_ASSERT(outPipeline->srvBufferCount < FFX_MAX_NUM_SRVS);

    uint32_t flattenedUavBufferCount = 0;

    for (uint32_t uavIndex = 0; uavIndex < shaderBlob.uavBufferCount; ++uavIndex)
    {
        uint32_t slotIndex = shaderBlob.boundUAVBuffers[uavIndex];
        uint32_t bindCount = shaderBlob.boundUAVBufferCounts[uavIndex];

        for (uint32_t arrayIndex = 0; arrayIndex < bindCount; arrayIndex++)
        {
            uint32_t bindingIndex = flattenedUavBufferCount++;

            outPipeline->uavBufferBindings[bindingIndex].slotIndex  = slotIndex;
            outPipeline->uavBufferBindings[bindingIndex].arrayIndex = arrayIndex;
            ffxCopyBoundedString(outPipeline->uavBufferBindings[bindingIndex].name, shaderBlob.boundUAVBufferNames[uavIndex]);
        }
    }

    outPipeline->uavBufferCount = flattenedUavBufferCount;
    FFX_ASSERT(outPipeline->uavBufferCount < FFX_MAX_NUM_UAVS);

    {
        uint32_t flattenedSrvTensorCount = 0;

        for (uint32_t tensorIndex = 0; tensorIndex < shaderBlob.srvTensorCount; ++tensorIndex)
        {
            uint32_t slotIndex = shaderBlob.boundSRVTensors[tensorIndex];
            uint32_t bindCount = shaderBlob.boundSRVTensorCounts[tensorIndex];

            for (uint32_t arrayIndex = 0; arrayIndex < bindCount; arrayIndex++)
            {
                uint32_t bindingIndex = flattenedSrvTensorCount++;

                outPipeline->srvTensorBindings[bindingIndex].slotIndex  = slotIndex;
                outPipeline->srvTensorBindings[bindingIndex].arrayIndex = arrayIndex;
                ffxCopyBoundedString(outPipeline->srvTensorBindings[bindingIndex].name, shaderBlob.boundSRVTensorNames[tensorIndex]);
            }
        }

        outPipeline->srvTensorCount = flattenedSrvTensorCount;
        FFX_ASSERT(outPipeline->srvTensorCount < FFX_MAX_NUM_TENSORS);
    }

    {
        uint32_t flattenedUavTensorCount = 0;

        for (uint32_t tensorIndex = 0; tensorIndex < shaderBlob.uavTensorCount; ++tensorIndex)
        {
            uint32_t slotIndex = shaderBlob.boundUAVTensors[tensorIndex];
            uint32_t bindCount = shaderBlob.boundUAVTensorCounts[tensorIndex];

            for (uint32_t arrayIndex = 0; arrayIndex < bindCount; arrayIndex++)
            {
                uint32_t bindingIndex = flattenedUavTensorCount++;

                outPipeline->uavTensorBindings[bindingIndex].slotIndex  = slotIndex;
                outPipeline->uavTensorBindings[bindingIndex].arrayIndex = arrayIndex;
                ffxCopyBoundedString(outPipeline->uavTensorBindings[bindingIndex].name, shaderBlob.boundUAVTensorNames[tensorIndex]);
            }
        }

        outPipeline->uavTensorCount = flattenedUavTensorCount;
        FFX_ASSERT(outPipeline->uavTensorCount < FFX_MAX_NUM_TENSORS);
    }

    for (uint32_t cbIndex = 0; cbIndex < shaderBlob.cbvCount; ++cbIndex)
    {
        outPipeline->constantBufferBindings[cbIndex].slotIndex  = shaderBlob.boundConstantBuffers[cbIndex];
        outPipeline->constantBufferBindings[cbIndex].arrayIndex = 1;
        ffxCopyBoundedString(outPipeline->constantBufferBindings[cbIndex].name, shaderBlob.boundConstantBufferNames[cbIndex]);
    }

    outPipeline->constCount = shaderBlob.cbvCount;
    FFX_ASSERT(outPipeline->constCount < FFX_MAX_NUM_CONST_BUFFERS);

    outPipeline->staticTextureSrvCount = staticTextureSrvCount;
    FFX_ASSERT(outPipeline->staticTextureSrvCount <= effectContext.bindlessTextureSrvHeapSize);

    outPipeline->staticBufferSrvCount = staticBufferSrvCount;
    FFX_ASSERT(outPipeline->staticBufferSrvCount <= effectContext.bindlessBufferSrvHeapSize);

    outPipeline->staticTextureUavCount = staticTextureUavCount;
    FFX_ASSERT(outPipeline->staticTextureUavCount <= effectContext.bindlessTextureUavHeapSize);

    outPipeline->staticBufferUavCount = staticBufferUavCount;
    FFX_ASSERT(outPipeline->staticBufferUavCount <= effectContext.bindlessBufferUavHeapSize);

    // Todo when needed
    //outPipeline->samplerCount      = shaderBlob.samplerCount;
    //outPipeline->rtAccelStructCount= shaderBlob.rtAccelStructCount;

    //////////////////////////////////////////////////////////////////////////
    // pipeline creation

    // shader module
    VkShaderModuleCreateInfo shaderModuleCreateInfo = {};
    shaderModuleCreateInfo.sType                    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    shaderModuleCreateInfo.pCode                    = (uint32_t*)shaderBlob.data;
    shaderModuleCreateInfo.codeSize                 = shaderBlob.size;

    const VkResult fragmentShaderResult =
        VulkanWrapper().vkCreateShaderModule(backendContext->device, &shaderModuleCreateInfo, nullptr, &pPipelineLayout->fragShaderModule);
    if (fragmentShaderResult != VK_SUCCESS)
    {
        PrintBackendError(backendInterface, "vkCreateShaderModule (fragment shader)", fragmentShaderResult);
        return FFX_ERROR_BACKEND_API_ERROR;
    }

    shaderModuleCreateInfo          = {};
    shaderModuleCreateInfo.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    shaderModuleCreateInfo.pCode    = (uint32_t*)vertShaderBlob.data;
    shaderModuleCreateInfo.codeSize = vertShaderBlob.size;

    const VkResult vertexShaderResult =
        VulkanWrapper().vkCreateShaderModule(backendContext->device, &shaderModuleCreateInfo, nullptr, &pPipelineLayout->vertShaderModule);
    if (vertexShaderResult != VK_SUCCESS)
    {
        PrintBackendError(backendInterface, "vkCreateShaderModule (vertex shader)", vertexShaderResult);
        VulkanWrapper().vkDestroyShaderModule(backendContext->device, pPipelineLayout->fragShaderModule, nullptr);
        pPipelineLayout->fragShaderModule = VK_NULL_HANDLE;
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateShaderModule failed for the vertex shader");
    }

    // Setup the pipeline name
    ffxCopyBoundedString(outPipeline->name, pipelineDescription->name);

    return FFX_OK;
}

template <size_t SIZE, typename T>
int8_t findObject(T (&objs)[SIZE], uint64_t hash)
{
    int8_t idx = -1;

    for (int8_t i = 0; i < SIZE; i++)
    {
        objs[i].visitedFlag++;

        if (objs[i].hash == hash)
        {
            objs[i].visitedFlag = 0;
            idx                 = i;
        }
    }

    return idx;
}

template <size_t SIZE, typename T>
uint8_t getLRUIndex(T (&objs)[SIZE])
{
    FfxUInt32 max = 0;
    uint8_t   idx = 0;

    for (uint8_t i = 0; i < SIZE; i++)
    {
        if (objs[i].visitedFlag > max)
        {
            max = objs[i].visitedFlag;
            idx = i;
        }
    }

    objs[idx].visitedFlag = 0;

    return idx;
}

FfxErrorCode getOrCreateFrameBuffer(BackendContext_VK* backendContext, FfxGpuJobDescription* job)
{
    FFX_ASSERT(NULL != backendContext);
    BackendContext_VK::PipelineLayout* pipelineLayout = reinterpret_cast<BackendContext_VK::PipelineLayout*>(job->fragmentJobDescriptor.pipeline.rootSignature);
    FfxPipelineState*                  pipeline       = &job->fragmentJobDescriptor.pipeline;

    std::array<VkImageView, FFX_MAX_NUM_RTS> attachments;
    for (FfxUInt32 rtIndex = 0; rtIndex < pipeline->rtCount; ++rtIndex)
    {
        const FfxUInt32       resourceIndex    = job->fragmentJobDescriptor.rtTextures[rtIndex].resource.internalIndex;
        VkImageViewCreateInfo createInfo       = {};
        createInfo.sType                       = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        createInfo.image                       = backendContext->pResources[resourceIndex].imageResource;
        createInfo.viewType                    = VK_IMAGE_VIEW_TYPE_2D;
        createInfo.format                      = getVkFormatFromSurfaceFormatAndUsage(backendContext->pResources[resourceIndex].resourceDescription.format,
                                                                 backendContext->pResources[resourceIndex].resourceDescription.usage);
        createInfo.components.r                = VK_COMPONENT_SWIZZLE_IDENTITY;
        createInfo.components.g                = VK_COMPONENT_SWIZZLE_IDENTITY;
        createInfo.components.b                = VK_COMPONENT_SWIZZLE_IDENTITY;
        createInfo.components.a                = VK_COMPONENT_SWIZZLE_IDENTITY;
        createInfo.subresourceRange.aspectMask = (backendContext->pResources[resourceIndex].resourceDescription.usage & FFX_RESOURCE_USAGE_DEPTHTARGET)
                                                     ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                     : VK_IMAGE_ASPECT_COLOR_BIT;
        createInfo.subresourceRange.baseMipLevel   = 0;
        createInfo.subresourceRange.levelCount     = 1;
        createInfo.subresourceRange.baseArrayLayer = 0;
        createInfo.subresourceRange.layerCount     = 1;

        // A new registration can reuse the VkImage handle of a retired image.
        uint64_t       hash           = arm::computeHash(&createInfo, sizeof(createInfo));
        const uint64_t registrationId = backendContext->pResources[resourceIndex].registrationId;
        hash                          = arm::appendHash(&registrationId, sizeof(registrationId), hash);

        int8_t idx = findObject(pipelineLayout->imageView, hash);

        // find image view
        if (idx != -1)
        {
            pipelineLayout->imageViewIndex = idx;
        }
        else
        {
            // not find, get lru index in the array
            pipelineLayout->imageViewIndex = getLRUIndex(pipelineLayout->imageView);

            if (pipelineLayout->imageView[pipelineLayout->imageViewIndex].handle != VK_NULL_HANDLE)
            {
                VulkanWrapper().vkDestroyImageView(backendContext->device, pipelineLayout->imageView[pipelineLayout->imageViewIndex].handle, VK_NULL_HANDLE);
            }

            if (VulkanWrapper().vkCreateImageView(
                    backendContext->device, &createInfo, nullptr, &pipelineLayout->imageView[pipelineLayout->imageViewIndex].handle) != VK_SUCCESS)
            {
                return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateImageView failed for a render target");
            }

            pipelineLayout->imageView[pipelineLayout->imageViewIndex].hash = hash;
        }

        attachments[rtIndex] = pipelineLayout->imageView[pipelineLayout->imageViewIndex].handle;
    }

    // A new view can reuse a handle held by an older cached framebuffer.
    uint64_t hash = arm::computeHash(attachments.data(), pipeline->rtCount * sizeof(attachments[0]));
    for (FfxUInt32 rtIndex = 0; rtIndex < pipeline->rtCount; ++rtIndex)
    {
        const FfxUInt32 resourceIndex  = job->fragmentJobDescriptor.rtTextures[rtIndex].resource.internalIndex;
        const uint64_t  registrationId = backendContext->pResources[resourceIndex].registrationId;
        hash                           = arm::appendHash(&registrationId, sizeof(registrationId), hash);
    }

    VkFramebufferCreateInfo fbufCreateInfo = {};
    fbufCreateInfo.sType                   = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fbufCreateInfo.renderPass              = pipelineLayout->renderPass[pipelineLayout->renderPassIndex].handle;
    fbufCreateInfo.attachmentCount         = pipeline->rtCount;
    fbufCreateInfo.width                   = job->fragmentJobDescriptor.viewport[0];
    fbufCreateInfo.height                  = job->fragmentJobDescriptor.viewport[1];
    fbufCreateInfo.layers                  = 1;

    hash = arm::appendHash(&fbufCreateInfo, sizeof(fbufCreateInfo), hash);

    fbufCreateInfo.pAttachments = attachments.data();

    int8_t idx = findObject(pipelineLayout->frameBuffer, hash);

    // find frame buffer
    if (idx != -1)
    {
        pipelineLayout->frameBufferIndex = idx;
    }
    else
    {
        // not find, get lru index in the array
        pipelineLayout->frameBufferIndex = getLRUIndex(pipelineLayout->frameBuffer);

        if (pipelineLayout->frameBuffer[pipelineLayout->frameBufferIndex].handle != VK_NULL_HANDLE)
        {
            VulkanWrapper().vkDestroyFramebuffer(backendContext->device, pipelineLayout->frameBuffer[pipelineLayout->frameBufferIndex].handle, VK_NULL_HANDLE);
        }

        if (VulkanWrapper().vkCreateFramebuffer(
                backendContext->device, &fbufCreateInfo, nullptr, &pipelineLayout->frameBuffer[pipelineLayout->frameBufferIndex].handle) != VK_SUCCESS)
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateFramebuffer failed");
        }

        pipelineLayout->frameBuffer[pipelineLayout->frameBufferIndex].hash = hash;
    }

    return FFX_OK;
}

FfxErrorCode getOrCreateRenderPass(BackendContext_VK* backendContext, FfxGpuJobDescription* job)
{
    FFX_ASSERT(NULL != backendContext);
    BackendContext_VK::PipelineLayout* pipelineLayout = reinterpret_cast<BackendContext_VK::PipelineLayout*>(job->fragmentJobDescriptor.pipeline.rootSignature);
    FfxPipelineState*                  pipeline       = &job->fragmentJobDescriptor.pipeline;

    std::array<VkAttachmentDescription, FFX_MAX_NUM_RTS> attachmentDescriptions;
    std::array<VkAttachmentReference, FFX_MAX_NUM_RTS>   colorAttachmentReferences;

    for (FfxUInt32 rtIndex = 0; rtIndex < pipeline->rtCount; ++rtIndex)
    {
        const FfxUInt32         resourceIndex         = job->fragmentJobDescriptor.rtTextures[rtIndex].resource.internalIndex;
        VkAttachmentDescription attachmentDescription = {};
        // NOLINTNEXTLINE(clang-analyzer-core.NullDereference): The internal caller requires the non-null context asserted above.
        attachmentDescription.format = getVkFormatFromSurfaceFormatAndUsage(backendContext->pResources[resourceIndex].resourceDescription.format,
                                                                            backendContext->pResources[resourceIndex].resourceDescription.usage);
        if (attachmentDescription.format == VK_FORMAT_A2R10G10B10_UNORM_PACK32 || attachmentDescription.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
        {
            FFX_VALIDATE(validatePacked10FormatUsageVK(backendContext,
                                                       backendContext->pResources[resourceIndex].resourceDescription.format,
                                                       FFX_RESOURCE_USAGE_RENDERTARGET,
                                                       VK_IMAGE_TILING_OPTIMAL));
            if (!(backendContext->pResources[resourceIndex].resourceDescription.usage & FFX_RESOURCE_USAGE_RENDERTARGET))
                return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "packed 10-bit render target requires render-target image usage");
        }
        attachmentDescription.samples        = VK_SAMPLE_COUNT_1_BIT;
        attachmentDescription.loadOp         = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachmentDescription.storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
        attachmentDescription.stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachmentDescription.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachmentDescription.initialLayout  = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        attachmentDescription.finalLayout    = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        attachmentDescriptions[rtIndex] = attachmentDescription;

        VkAttachmentReference colorAttachmentReference = {};
        colorAttachmentReference.attachment            = rtIndex;
        colorAttachmentReference.layout                = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        colorAttachmentReferences[rtIndex] = colorAttachmentReference;
    }

    uint64_t hash = arm::computeHash(attachmentDescriptions.data(), pipeline->rtCount * sizeof(attachmentDescriptions[0]));
    hash          = arm::appendHash(colorAttachmentReferences.data(), pipeline->rtCount * sizeof(colorAttachmentReferences[0]), hash);

    // Note: this is a description of how the attachments of the render pass will be used in this sub pass
    // e.g. if they will be read in shaders and/or drawn to
    VkSubpassDescription subPassDescription = {};
    subPassDescription.pipelineBindPoint    = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subPassDescription.colorAttachmentCount = pipeline->rtCount;
    subPassDescription.pColorAttachments    = colorAttachmentReferences.data();

    // Create the render pass
    VkRenderPassCreateInfo renderPassCreateInfo = {};
    renderPassCreateInfo.sType                  = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    renderPassCreateInfo.attachmentCount        = pipeline->rtCount;
    renderPassCreateInfo.pAttachments           = attachmentDescriptions.data();
    renderPassCreateInfo.subpassCount           = 1;
    renderPassCreateInfo.pSubpasses             = &subPassDescription;

    int8_t idx = findObject(pipelineLayout->renderPass, hash);

    // find render pass
    if (idx != -1)
    {
        pipelineLayout->renderPassIndex = idx;
    }
    else
    {
        // not find, get lru index in the array
        pipelineLayout->renderPassIndex = getLRUIndex(pipelineLayout->renderPass);

        if (pipelineLayout->renderPass[pipelineLayout->renderPassIndex].handle != VK_NULL_HANDLE)
        {
            VulkanWrapper().vkDestroyRenderPass(backendContext->device, pipelineLayout->renderPass[pipelineLayout->renderPassIndex].handle, VK_NULL_HANDLE);
        }

        if (VulkanWrapper().vkCreateRenderPass(
                backendContext->device, &renderPassCreateInfo, nullptr, &pipelineLayout->renderPass[pipelineLayout->renderPassIndex].handle) != VK_SUCCESS)
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateRenderPass failed");
        }

        pipelineLayout->renderPass[pipelineLayout->renderPassIndex].hash = hash;
    }

    return FFX_OK;
}

FfxErrorCode getOrCreateGraphicsPipeline(BackendContext_VK* backendContext, FfxGpuJobDescription* job, FfxLogMessageCallback callback)
{
    FFX_ASSERT(NULL != backendContext);
    BackendContext_VK::PipelineLayout* pipelineLayout = reinterpret_cast<BackendContext_VK::PipelineLayout*>(job->fragmentJobDescriptor.pipeline.rootSignature);
    FfxPipelineState*                  pipeline       = &job->fragmentJobDescriptor.pipeline;

    // pipeline only depends on render pass, so compute hash first
    uint64_t hash = arm::computeHash(&pipelineLayout->renderPass[pipelineLayout->renderPassIndex].handle,
                                     sizeof(pipelineLayout->renderPass[pipelineLayout->renderPassIndex].handle));

    int8_t idx = findObject(pipelineLayout->graphicsPipeline, hash);

    // find graphics pipeline
    if (idx != -1)
    {
        pipelineLayout->graphicsPipelineIndex = idx;

        // set the pipeline
        pipeline->pipeline = reinterpret_cast<FfxPipeline>(pipelineLayout->graphicsPipeline[pipelineLayout->graphicsPipelineIndex].handle);

        return FFX_OK;
    }

    // fill out shader stage create info
    VkPipelineShaderStageCreateInfo fragShaderStageCreateInfo = {};
    fragShaderStageCreateInfo.sType                           = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    fragShaderStageCreateInfo.stage                           = VK_SHADER_STAGE_FRAGMENT_BIT;
    fragShaderStageCreateInfo.pName                           = "main";
    fragShaderStageCreateInfo.module                          = pipelineLayout->fragShaderModule;

    ShaderSpecialization specialization;
    fragShaderStageCreateInfo.pSpecializationInfo =
        initializeShaderSpecialization(specialization, ffxGetShaderSpecialization(pipelineLayout->specializationEffect, pipelineLayout->specializationOptions));

    VkPipelineShaderStageCreateInfo vertShaderStageCreateInfo = {};
    vertShaderStageCreateInfo.sType                           = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    vertShaderStageCreateInfo.stage                           = VK_SHADER_STAGE_VERTEX_BIT;
    vertShaderStageCreateInfo.pName                           = "main";
    vertShaderStageCreateInfo.module                          = pipelineLayout->vertShaderModule;

    VkPipelineShaderStageCreateInfo shaderStages[] = {vertShaderStageCreateInfo, fragShaderStageCreateInfo};

    // Describe vertex input
    VkPipelineVertexInputStateCreateInfo vertexInputCreateInfo = {};
    vertexInputCreateInfo.sType                                = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vertexInputCreateInfo.vertexBindingDescriptionCount        = 0;
    vertexInputCreateInfo.pVertexBindingDescriptions           = nullptr;
    vertexInputCreateInfo.vertexAttributeDescriptionCount      = 0;
    vertexInputCreateInfo.pVertexAttributeDescriptions         = nullptr;

    // Describe input assembly
    VkPipelineInputAssemblyStateCreateInfo inputAssemblyCreateInfo = {};
    inputAssemblyCreateInfo.sType                                  = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    inputAssemblyCreateInfo.topology                               = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    inputAssemblyCreateInfo.primitiveRestartEnable                 = VK_FALSE;

    VkPipelineViewportStateCreateInfo viewportCreateInfo = {};
    viewportCreateInfo.sType                             = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportCreateInfo.viewportCount                     = 1;
    viewportCreateInfo.scissorCount                      = 1;

    VkDynamicState                   dynamicState[2]        = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicStateCreateInfo = {};
    dynamicStateCreateInfo.sType                            = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamicStateCreateInfo.dynamicStateCount                = 2;
    dynamicStateCreateInfo.pDynamicStates                   = dynamicState;

    VkPipelineRasterizationStateCreateInfo rasterizationCreateInfo = {};
    rasterizationCreateInfo.sType                                  = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterizationCreateInfo.depthClampEnable                       = VK_FALSE;
    rasterizationCreateInfo.rasterizerDiscardEnable                = VK_FALSE;
    rasterizationCreateInfo.polygonMode                            = VK_POLYGON_MODE_FILL;
    rasterizationCreateInfo.cullMode                               = VK_CULL_MODE_BACK_BIT;
    rasterizationCreateInfo.frontFace                              = VK_FRONT_FACE_CLOCKWISE;
    rasterizationCreateInfo.depthBiasEnable                        = VK_FALSE;
    rasterizationCreateInfo.depthBiasConstantFactor                = 0.0f;
    rasterizationCreateInfo.depthBiasClamp                         = 0.0f;
    rasterizationCreateInfo.depthBiasSlopeFactor                   = 0.0f;
    rasterizationCreateInfo.lineWidth                              = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisampleCreateInfo = {};
    multisampleCreateInfo.sType                                = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisampleCreateInfo.rasterizationSamples                 = VK_SAMPLE_COUNT_1_BIT;
    multisampleCreateInfo.sampleShadingEnable                  = VK_FALSE;
    multisampleCreateInfo.minSampleShading                     = 1.0f;  // 0.f
    multisampleCreateInfo.alphaToCoverageEnable                = VK_FALSE;
    multisampleCreateInfo.alphaToOneEnable                     = VK_FALSE;

    std::array<VkPipelineColorBlendAttachmentState, FFX_MAX_NUM_RTS> colorBlendAttachmentStates;
    for (FfxUInt32 rtIndex = 0; rtIndex < pipeline->rtCount; ++rtIndex)
    {
        VkPipelineColorBlendAttachmentState colorBlendAttachmentState = {};
        colorBlendAttachmentState.blendEnable                         = VK_FALSE;
        colorBlendAttachmentState.srcColorBlendFactor                 = VK_BLEND_FACTOR_ONE;
        colorBlendAttachmentState.dstColorBlendFactor                 = VK_BLEND_FACTOR_ZERO;
        colorBlendAttachmentState.colorBlendOp                        = VK_BLEND_OP_ADD;
        colorBlendAttachmentState.srcAlphaBlendFactor                 = VK_BLEND_FACTOR_ONE;
        colorBlendAttachmentState.dstAlphaBlendFactor                 = VK_BLEND_FACTOR_ZERO;
        colorBlendAttachmentState.alphaBlendOp                        = VK_BLEND_OP_ADD;
        colorBlendAttachmentState.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

        colorBlendAttachmentStates[rtIndex] = colorBlendAttachmentState;
    }

    VkPipelineColorBlendStateCreateInfo colorBlendCreateInfo = {};
    colorBlendCreateInfo.sType                               = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    colorBlendCreateInfo.logicOpEnable                       = VK_FALSE;
    colorBlendCreateInfo.logicOp                             = VK_LOGIC_OP_COPY;
    colorBlendCreateInfo.attachmentCount                     = pipeline->rtCount;
    colorBlendCreateInfo.pAttachments                        = colorBlendAttachmentStates.data();
    colorBlendCreateInfo.blendConstants[0]                   = 0.0f;
    colorBlendCreateInfo.blendConstants[1]                   = 0.0f;
    colorBlendCreateInfo.blendConstants[2]                   = 0.0f;
    colorBlendCreateInfo.blendConstants[3]                   = 0.0f;

    // Create the graphics pipeline
    VkGraphicsPipelineCreateInfo pipelineCreateInfo = {};
    pipelineCreateInfo.sType                        = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipelineCreateInfo.stageCount                   = 2;
    pipelineCreateInfo.pStages                      = shaderStages;
    pipelineCreateInfo.pVertexInputState            = &vertexInputCreateInfo;
    pipelineCreateInfo.pInputAssemblyState          = &inputAssemblyCreateInfo;
    pipelineCreateInfo.pViewportState               = &viewportCreateInfo;
    pipelineCreateInfo.pRasterizationState          = &rasterizationCreateInfo;
    pipelineCreateInfo.pMultisampleState            = &multisampleCreateInfo;
    pipelineCreateInfo.pColorBlendState             = &colorBlendCreateInfo;
    pipelineCreateInfo.pDynamicState                = &dynamicStateCreateInfo;
    pipelineCreateInfo.layout                       = pipelineLayout->pipelineLayout;
    pipelineCreateInfo.renderPass                   = pipelineLayout->renderPass[pipelineLayout->renderPassIndex].handle;
    pipelineCreateInfo.subpass                      = 0;
    pipelineCreateInfo.basePipelineHandle           = VK_NULL_HANDLE;
    pipelineCreateInfo.basePipelineIndex            = -1;

    // not find, get lru index in the array
    pipelineLayout->graphicsPipelineIndex = getLRUIndex(pipelineLayout->graphicsPipeline);

    if (pipelineLayout->graphicsPipeline[pipelineLayout->graphicsPipelineIndex].handle != VK_NULL_HANDLE)
    {
        VulkanWrapper().vkDestroyPipeline(
            backendContext->device, pipelineLayout->graphicsPipeline[pipelineLayout->graphicsPipelineIndex].handle, VK_NULL_HANDLE);
    }

    const VkResult result = VulkanWrapper().vkCreateGraphicsPipelines(backendContext->device,
                                                                      VK_NULL_HANDLE,
                                                                      1,
                                                                      &pipelineCreateInfo,
                                                                      nullptr,
                                                                      &pipelineLayout->graphicsPipeline[pipelineLayout->graphicsPipelineIndex].handle);
    if (result != VK_SUCCESS)
    {
        PrintBackendError(callback, "vkCreateGraphicsPipelines", result);
        return FFX_ERROR_BACKEND_API_ERROR;
    }

    pipelineLayout->graphicsPipeline[pipelineLayout->graphicsPipelineIndex].hash = hash;

    // set the pipeline
    pipeline->pipeline = reinterpret_cast<FfxPipeline>(pipelineLayout->graphicsPipeline[pipelineLayout->graphicsPipelineIndex].handle);

    return FFX_OK;
}

FfxErrorCode CreateDataGraphPipelineVK(FfxInterface*                 backendInterface,
                                       FfxEffect                     effect,
                                       FfxPass                       passId,
                                       uint32_t                      permutationOptions,
                                       const FfxPipelineDescription* desc,
                                       FfxUInt32                     effectContextId,
                                       FfxUInt32                     dataGraphWidth,
                                       FfxUInt32                     dataGraphHeight,
                                       FfxPipelineState*             outPipeline)
{
    FFX_ASSERT(NULL != backendInterface);
    FFX_ASSERT(desc != nullptr);

    BackendContext_VK*                backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    BackendContext_VK::EffectContext& effectContext  = backendContext->pEffectContexts[effectContextId];

    // start by fetching the shader blob
    FfxDataGraphBlob dataGraphBlob = {};
    FFX_VALIDATE(backendInterface->fpGetPermutationBlobByIndex(effect, passId, permutationOptions, nullptr, nullptr, &dataGraphBlob));

    //////////////////////////////////////////////////////////////////////////
    // One root signature (or pipeline layout) per pipeline
    FFX_ASSERT_MESSAGE(effectContext.nextPipelineLayout < (effectContextId * FFX_MAX_PASS_COUNT) + FFX_MAX_PASS_COUNT,
                       "FFXInterface: Vulkan: Ran out of pipeline layouts. Please increase FFX_MAX_PASS_COUNT");
    BackendContext_VK::PipelineLayout* pPipelineLayout = &backendContext->pPipelineLayouts[effectContext.nextPipelineLayout++];

    // Setup descriptor sets
    std::vector<VkDescriptorSetLayoutBinding> layoutBindings;

    // Support more when needed
    VkShaderStageFlags shaderStageFlags = VK_SHADER_STAGE_ALL;

    // Input Tensors
    for (uint32_t tensorIndex = 0; tensorIndex < dataGraphBlob.inputTensorNums; ++tensorIndex)
    {
        VkDescriptorSetLayoutBinding binding = {dataGraphBlob.inputTensorBindings[tensorIndex], VK_DESCRIPTOR_TYPE_TENSOR_ARM, 1, shaderStageFlags, nullptr};
        layoutBindings.emplace_back(binding);
    }

    // Output Tensors
    for (uint32_t tensorIndex = 0; tensorIndex < dataGraphBlob.outputTensorNums; ++tensorIndex)
    {
        VkDescriptorSetLayoutBinding binding = {dataGraphBlob.outputTensorBindings[tensorIndex], VK_DESCRIPTOR_TYPE_TENSOR_ARM, 1, shaderStageFlags, nullptr};
        layoutBindings.emplace_back(binding);
    }

    FFX_ASSERT(layoutBindings.size() <= MAX_DESCRIPTOR_SET_LAYOUTS);

    // Create the descriptor layout
    VkDescriptorSetLayoutCreateInfo layoutInfo = {};
    layoutInfo.sType                           = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount                    = static_cast<uint32_t>(layoutBindings.size());
    layoutInfo.pBindings                       = layoutBindings.data();

    if (VulkanWrapper().vkCreateDescriptorSetLayout(backendContext->device, &layoutInfo, nullptr, &pPipelineLayout->descriptorSetLayout) != VK_SUCCESS)
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateDescriptorSetLayout failed for the data graph pipeline");
    }

    // allocate descriptor sets
    pPipelineLayout->descriptorSetIndex = 0;
    for (uint32_t i = 0; i < (FFX_MAX_QUEUED_FRAMES * MAX_PIPELINE_USAGE_PER_FRAME); i++)
    {
        VkDescriptorSetAllocateInfo allocateInfo = {};
        allocateInfo.sType                       = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocateInfo.descriptorPool              = backendContext->descriptorPool;
        allocateInfo.descriptorSetCount          = 1;
        allocateInfo.pSetLayouts                 = &pPipelineLayout->descriptorSetLayout;

        if (VulkanWrapper().vkAllocateDescriptorSets(backendContext->device, &allocateInfo, &pPipelineLayout->descriptorSets[i]) != VK_SUCCESS)
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkAllocateDescriptorSets failed for the data graph pipeline");
        }
    }

    // create the pipeline layout
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
    pipelineLayoutInfo.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount         = 1;
    pipelineLayoutInfo.pSetLayouts            = &pPipelineLayout->descriptorSetLayout;
    pipelineLayoutInfo.pushConstantRangeCount = 0;
    pipelineLayoutInfo.pPushConstantRanges    = nullptr;

    if (VulkanWrapper().vkCreatePipelineLayout(backendContext->device, &pipelineLayoutInfo, nullptr, &pPipelineLayout->pipelineLayout) != VK_SUCCESS)
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreatePipelineLayout failed for the data graph pipeline");
    }

    pPipelineLayout->effectContextId = effectContextId;

    // set the root signature to pipeline
    outPipeline->rootSignature = reinterpret_cast<FfxRootSignature>(pPipelineLayout);

    outPipeline->cmdSignature = nullptr;

    outPipeline->uavTensorCount = dataGraphBlob.outputTensorNums;
    FFX_ASSERT(outPipeline->uavTensorCount < FFX_MAX_NUM_TENSORS);
    for (uint32_t tensorIndex = 0; tensorIndex < dataGraphBlob.outputTensorNums; ++tensorIndex)
    {
        outPipeline->uavTensorBindings[tensorIndex].slotIndex  = dataGraphBlob.outputTensorBindings[tensorIndex];
        outPipeline->uavTensorBindings[tensorIndex].arrayIndex = 0;
        ffxCopyBoundedString(outPipeline->uavTensorBindings[tensorIndex].name, dataGraphBlob.outputTensorNames[tensorIndex]);
    }

    outPipeline->srvTensorCount = dataGraphBlob.inputTensorNums;
    FFX_ASSERT(outPipeline->srvTensorCount < FFX_MAX_NUM_TENSORS);
    for (uint32_t tensorIndex = 0; tensorIndex < dataGraphBlob.inputTensorNums; ++tensorIndex)
    {
        outPipeline->srvTensorBindings[tensorIndex].slotIndex  = dataGraphBlob.inputTensorBindings[tensorIndex];
        outPipeline->srvTensorBindings[tensorIndex].arrayIndex = 0;
        ffxCopyBoundedString(outPipeline->srvTensorBindings[tensorIndex].name, dataGraphBlob.inputTensorNames[tensorIndex]);
    }

    DescriptorSetBindingToShapeMap inputShapes = GetInputShapes(dataGraphBlob, dataGraphWidth, dataGraphHeight);

    ShapeInferenceResults ShapeInferenceResults =
        RunShapeInference(reinterpret_cast<const uint32_t*>(dataGraphBlob.graphData), dataGraphBlob.graphDataSize / 4, inputShapes);

    if (!ShapeInferenceResults.Success)
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "data graph shape inference failed");
    }

    // shader module
    VkShaderModule           shaderModule           = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo shaderModuleCreateInfo = {};
    shaderModuleCreateInfo.sType                    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    shaderModuleCreateInfo.pCode                    = ShapeInferenceResults.NewCode.data();
    shaderModuleCreateInfo.codeSize                 = ShapeInferenceResults.NewCode.size() * sizeof(ShapeInferenceResults.NewCode[0]);

    const VkResult shaderModuleResult = VulkanWrapper().vkCreateShaderModule(backendContext->device, &shaderModuleCreateInfo, nullptr, &shaderModule);
    if (shaderModuleResult != VK_SUCCESS)
    {
        PrintBackendError(backendInterface, "vkCreateShaderModule (data graph)", shaderModuleResult);
        return FFX_ERROR_BACKEND_API_ERROR;
    }

    std::vector<VkTensorDescriptionARM>         pipelineTensorConstantDescs;
    std::vector<VkDataGraphPipelineConstantARM> pipelineConstants;

    pipelineTensorConstantDescs.resize(dataGraphBlob.constantNums);

    for (FfxUInt32 constantIndex = 0; constantIndex < dataGraphBlob.constantNums; ++constantIndex)
    {
        // VUID-VkDataGraphPipelineConstantARM-pNext-09917 requires the tiling format must be linear.
        VkTensorDescriptionARM tensorDescription = {VK_STRUCTURE_TYPE_TENSOR_DESCRIPTION_ARM,
                                                    nullptr,
                                                    VK_TENSOR_TILING_LINEAR_ARM,
                                                    (VkFormat)dataGraphBlob.constantFormats[constantIndex],
                                                    dataGraphBlob.constantShapeSize[constantIndex],
                                                    dataGraphBlob.constantShapes[constantIndex],
                                                    nullptr,  // pStrides
                                                    VK_TENSOR_USAGE_DATA_GRAPH_BIT_ARM};

        pipelineTensorConstantDescs[constantIndex] = tensorDescription;

        VkDataGraphPipelineConstantARM pipelineConstant = {VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_CONSTANT_ARM,
                                                           &pipelineTensorConstantDescs[constantIndex],
                                                           dataGraphBlob.constantIds[constantIndex],
                                                           dataGraphBlob.constantDatas[constantIndex]};

        pipelineConstants.push_back(pipelineConstant);
    }

    VkDataGraphPipelineShaderModuleCreateInfoARM dataGraphPipelineShaderModuleCreateInfo = {VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_SHADER_MODULE_CREATE_INFO_ARM,
                                                                                            nullptr,
                                                                                            shaderModule,
                                                                                            dataGraphBlob.graphEntryPoint,
                                                                                            nullptr,
                                                                                            dataGraphBlob.constantNums,
                                                                                            pipelineConstants.data()};

    std::vector<VkTensorDescriptionARM>             tensorDescs;
    std::vector<VkDataGraphPipelineResourceInfoARM> resourceInfos;

    tensorDescs.resize(dataGraphBlob.inputTensorNums + dataGraphBlob.outputTensorNums);
    const auto isTensorBufferAliased = [&](const char* tensorName) -> bool {
        if (desc->dataGraphTensorInfo == nullptr || desc->dataGraphTensorInfoCount == 0 || tensorName == nullptr)
        {
            return false;
        }

        for (FfxUInt32 tensorInfoIndex = 0; tensorInfoIndex < desc->dataGraphTensorInfoCount; ++tensorInfoIndex)
        {
            const FfxDataGraphTensorInfo& tensorInfo = desc->dataGraphTensorInfo[tensorInfoIndex];
            if (tensorInfo.resourceName != nullptr && 0 == strcmp(tensorInfo.resourceName, tensorName))
            {
                return tensorInfo.bufferAliased;
            }
        }

        return false;
    };

    constexpr uint32_t MESSAGE_BUFFER_SIZE = 256;
    char               message[MESSAGE_BUFFER_SIZE];
    for (FfxUInt32 tensorIndex = 0; tensorIndex < dataGraphBlob.inputTensorNums; ++tensorIndex)
    {
        std::pair<uint32_t, uint32_t> binding{0, dataGraphBlob.inputTensorBindings[tensorIndex]};  // [set, binding]
        const auto&                   tensorShape       = ShapeInferenceResults.Shapes[binding];
        const uint32_t                dimensionCount    = static_cast<uint32_t>(tensorShape.size());
        const bool                    bufferAliased     = isTensorBufferAliased(dataGraphBlob.inputTensorNames[tensorIndex]);
        VkTensorDescriptionARM        tensorDescription = {VK_STRUCTURE_TYPE_TENSOR_DESCRIPTION_ARM,
                                                    nullptr,
                                                    GetTensorTiling(bufferAliased),
                                                    (VkFormat)dataGraphBlob.inputTensorFormats[tensorIndex],
                                                    dimensionCount,
                                                    tensorShape.data(),
                                                    nullptr,  // pStrides
                                                    VK_TENSOR_USAGE_DATA_GRAPH_BIT_ARM};

        tensorDescs[tensorIndex] = tensorDescription;

        VkDataGraphPipelineResourceInfoARM resourceInfo = {
            VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_RESOURCE_INFO_ARM,
            &tensorDescs[tensorIndex],
            binding.first,   // descriptorSet
            binding.second,  // binding
            0                // array element
        };

        resourceInfos.push_back(resourceInfo);

        snprintf(message,
                 MESSAGE_BUFFER_SIZE,
                 "Input tensor %u: set=%u, binding=%u, rank=%u, buffer_aliased=%u\n",
                 tensorIndex,
                 binding.first,
                 binding.second,
                 dimensionCount,
                 (uint32_t)bufferAliased);
        PrintMessage(backendInterface, FFX_MESSAGE_TYPE_INFO, message);
        for (uint32_t i = 0; i < dimensionCount; ++i)
        {
            snprintf(message, MESSAGE_BUFFER_SIZE, "\tDimension[%u]: %lld\n", i, static_cast<long long>(tensorShape[i]));
            PrintMessage(backendInterface, FFX_MESSAGE_TYPE_INFO, message);
        }
    }

    // output tensors infos
    for (FfxUInt32 tensorIndex = 0; tensorIndex < dataGraphBlob.outputTensorNums; ++tensorIndex)
    {
        std::pair<uint32_t, uint32_t> binding{0, dataGraphBlob.outputTensorBindings[tensorIndex]};  // [set, binding]
        const auto&                   tensorShape    = ShapeInferenceResults.Shapes[binding];
        const uint32_t                dimensionCount = static_cast<uint32_t>(tensorShape.size());
        const bool                    bufferAliased  = isTensorBufferAliased(dataGraphBlob.outputTensorNames[tensorIndex]);

        VkTensorDescriptionARM tensorDescription = {VK_STRUCTURE_TYPE_TENSOR_DESCRIPTION_ARM,
                                                    nullptr,
                                                    GetTensorTiling(bufferAliased),
                                                    (VkFormat)dataGraphBlob.outputTensorFormats[tensorIndex],
                                                    dimensionCount,
                                                    tensorShape.data(),
                                                    nullptr,  // pStrides
                                                    VK_TENSOR_USAGE_DATA_GRAPH_BIT_ARM};

        tensorDescs[tensorIndex + dataGraphBlob.inputTensorNums] = tensorDescription;

        VkDataGraphPipelineResourceInfoARM resourceInfo = {
            VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_RESOURCE_INFO_ARM,
            &tensorDescs[tensorIndex + dataGraphBlob.inputTensorNums],
            binding.first,   // descriptorSet
            binding.second,  // binding
            0                // array element
        };

        resourceInfos.push_back(resourceInfo);

        snprintf(message,
                 MESSAGE_BUFFER_SIZE,
                 "Output tensor %u: set=%u, binding=%u, rank=%u, buffer_aliased=%u\n",
                 tensorIndex,
                 binding.first,
                 binding.second,
                 dimensionCount,
                 (uint32_t)bufferAliased);
        PrintMessage(backendInterface, FFX_MESSAGE_TYPE_INFO, message);
        for (uint32_t i = 0; i < dimensionCount; ++i)
        {
            snprintf(message, MESSAGE_BUFFER_SIZE, "\tDimension[%u]: %lld\n", i, static_cast<long long>(tensorShape[i]));
            PrintMessage(backendInterface, FFX_MESSAGE_TYPE_INFO, message);
        }
    }

    // create the data graph pipeline
    VkDataGraphPipelineCreateInfoARM pipelineCreateInfo = {
        VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_CREATE_INFO_ARM,
        &dataGraphPipelineShaderModuleCreateInfo,
        0,                                            // flags
        pPipelineLayout->pipelineLayout,              // layout
        static_cast<uint32_t>(resourceInfos.size()),  // resourceInfoCount
        resourceInfos.data(),                         // pResourceInfos
    };

    VkPipeline     dataGraphPipeline = VK_NULL_HANDLE;
    const VkResult result            = VulkanWrapper().vkCreateDataGraphPipelinesARM(
        backendContext->device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &pipelineCreateInfo, nullptr, &dataGraphPipeline);
    if (result != VK_SUCCESS)
    {
        PrintBackendError(backendInterface, "vkCreateDataGraphPipelinesARM", result);
        return FFX_ERROR_BACKEND_API_ERROR;
    }

    // done with shader module, so clean up
    VulkanWrapper().vkDestroyShaderModule(backendContext->device, shaderModule, nullptr);

    // set the pipeline
    outPipeline->pipeline = reinterpret_cast<FfxPipeline>(dataGraphPipeline);

    // Setup the pipeline name
    ffxCopyBoundedString(outPipeline->name, desc->name);

    const VkDataGraphPipelineSessionCreateInfoARM sessionCreateInfo = {
        VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_SESSION_CREATE_INFO_ARM, nullptr, 0, dataGraphPipeline};

    VkDataGraphPipelineSessionARM session;
    if (VulkanWrapper().vkCreateDataGraphPipelineSessionARM(backendContext->device, &sessionCreateInfo, nullptr, &session))
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateDataGraphPipelineSessionARM failed");
    }

    // Use cpp standard way (eg.reinterpret_cast) to store opaque vulkan handles in generic pointers
    outPipeline->session = reinterpret_cast<FfxDataGraphPipelineSession>(session);

    // Query the number of bind points to which memory must be bound
    uint32_t                                               numRequiredBindPoints = 0;
    VkDataGraphPipelineSessionBindPointRequirementsInfoARM bindPointReqsInfo     = {
        VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_SESSION_BIND_POINT_REQUIREMENTS_INFO_ARM, nullptr, session};

    if (VulkanWrapper().vkGetDataGraphPipelineSessionBindPointRequirementsARM(backendContext->device, &bindPointReqsInfo, &numRequiredBindPoints, nullptr))
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "failed to query data graph session bind point requirements");
    }

    // Query the list of bind points to which memory must be bound
    std::vector<VkDataGraphPipelineSessionBindPointRequirementARM> bindPointRequirements(
        numRequiredBindPoints, VkDataGraphPipelineSessionBindPointRequirementARM{VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_SESSION_BIND_POINT_REQUIREMENT_ARM});
    if (VulkanWrapper().vkGetDataGraphPipelineSessionBindPointRequirementsARM(
            backendContext->device, &bindPointReqsInfo, &numRequiredBindPoints, bindPointRequirements.data()))
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "failed to enumerate data graph session bind points");
    }

    FFX_ASSERT(numRequiredBindPoints >= 1);  // Transient bind point is required

    VkMemoryRequirements2 memreqs = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, nullptr, {}};
    for (uint32_t i = 0; i < numRequiredBindPoints; ++i)
    {
        if (bindPointRequirements[i].bindPoint == VK_DATA_GRAPH_PIPELINE_SESSION_BIND_POINT_TRANSIENT_ARM)
        {
            FFX_ASSERT(bindPointRequirements[i].bindPointType == VK_DATA_GRAPH_PIPELINE_SESSION_BIND_POINT_TYPE_MEMORY_ARM);

            VkDataGraphPipelineSessionMemoryRequirementsInfoARM info = {
                VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_SESSION_MEMORY_REQUIREMENTS_INFO_ARM, nullptr, session, bindPointRequirements[i].bindPoint, 0};

            VulkanWrapper().vkGetDataGraphPipelineSessionMemoryRequirementsARM(backendContext->device, &info, &memreqs);
            break;
        }
    }

    BackendContext_VK::Resource sessionMemoryResource = {};
    sessionMemoryResource.memoryProperties            = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

    const FfxErrorCode allocDataGraphMemResult =
        allocateDeviceMemory(backendContext, memreqs.memoryRequirements, sessionMemoryResource.memoryProperties, &sessionMemoryResource);
    if (allocDataGraphMemResult != FFX_OK)
    {
        return allocDataGraphMemResult;
    }

    pPipelineLayout->dataGraphSessionMemory     = sessionMemoryResource.deviceMemory;
    pPipelineLayout->dataGraphSessionMemorySize = memreqs.memoryRequirements.size;
    AddDataGraphMemoryUsage(effectContext.vramUsage, static_cast<uint64_t>(pPipelineLayout->dataGraphSessionMemorySize));

    const VkBindDataGraphPipelineSessionMemoryInfoARM bindInfo = {
        VK_STRUCTURE_TYPE_BIND_DATA_GRAPH_PIPELINE_SESSION_MEMORY_INFO_ARM,
        nullptr,
        session,
        VK_DATA_GRAPH_PIPELINE_SESSION_BIND_POINT_TRANSIENT_ARM,  // binding point
        0,                                                        // resource index
        pPipelineLayout->dataGraphSessionMemory,
        0  // memoryOffset
    };

    if (VulkanWrapper().vkBindDataGraphPipelineSessionMemoryARM(backendContext->device, 1, &bindInfo))
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "failed to bind data graph pipeline session memory");
    }

    return FFX_OK;
}

FfxErrorCode CreateOpticalFlowPipelineVK(
    FfxInterface* backendInterface, const char* name, const FfxOpticalFlowDescription& ofDesc, FfxUInt32 effectContextId, FfxPipelineState* outPipeline)
{
    FFX_ASSERT(NULL != backendInterface);
    FFX_ASSERT(NULL != outPipeline);

    BackendContext_VK*                backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    BackendContext_VK::EffectContext& effectContext  = backendContext->pEffectContexts[effectContextId];

    //////////////////////////////////////////////////////////////////////////
    // One root signature (or pipeline layout) per pipeline
    FFX_ASSERT_MESSAGE(effectContext.nextPipelineLayout < (effectContextId * FFX_MAX_PASS_COUNT) + FFX_MAX_PASS_COUNT,
                       "FFXInterface: Vulkan: Ran out of pipeline layouts. Please increase FFX_MAX_PASS_COUNT");
    BackendContext_VK::PipelineLayout* pPipelineLayout = &backendContext->pPipelineLayouts[effectContext.nextPipelineLayout++];

    // Setup descriptor sets
    VkDescriptorSetLayoutBinding layoutBindings[MAX_DESCRIPTOR_SET_LAYOUTS];
    uint32_t                     numLayoutBindings = 0;

    VkShaderStageFlags shaderStageFlags = VK_SHADER_STAGE_ALL;

    const uint32_t srvBindingCount = ofDesc.srvTextureCount;
    const uint32_t uavBindingCount = ofDesc.uavTextureCount;

    const char**                  srvNames           = ofDesc.boundSRVTextureNames;
    uint32_t*                     srvBindings        = ofDesc.boundSRVTextures;
    uint32_t*                     srvBindCounts      = ofDesc.boundSRVTextureCounts;
    uint32_t*                     srvSets            = ofDesc.boundSRVTextureSpaces;
    FfxOpticalFlowConnectionType* srvConnectionTypes = ofDesc.boundSRVTextureConnectionType;
    FfxSurfaceFormat*             srvFormats         = ofDesc.boundSRVTextureFormats;

    const char**                  uavNames           = ofDesc.boundUAVTextureNames;
    uint32_t*                     uavBindings        = ofDesc.boundUAVTextures;
    uint32_t*                     uavBindCounts      = ofDesc.boundUAVTextureCounts;
    uint32_t*                     uavSets            = ofDesc.boundUAVTextureSpaces;
    FfxOpticalFlowConnectionType* uavConnectionTypes = ofDesc.boundUAVTextureConnectionType;
    FfxSurfaceFormat*             uavFormats         = ofDesc.boundUAVTextureFormats;

    // Texture SRVs
    for (uint32_t srvIndex = 0; srvIndex < srvBindingCount; ++srvIndex)
    {
        layoutBindings[numLayoutBindings++] = {srvBindings[srvIndex], VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, srvBindCounts[srvIndex], shaderStageFlags, nullptr};
    }

    // Texture UAVs
    for (uint32_t uavIndex = 0; uavIndex < uavBindingCount; ++uavIndex)
    {
        layoutBindings[numLayoutBindings++] = {uavBindings[uavIndex], VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, uavBindCounts[uavIndex], shaderStageFlags, nullptr};
    }

    // Create the descriptor layout
    VkDescriptorSetLayoutCreateInfo layoutInfo = {};
    layoutInfo.sType                           = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount                    = numLayoutBindings;
    layoutInfo.pBindings                       = &layoutBindings[0];

    if (VulkanWrapper().vkCreateDescriptorSetLayout(backendContext->device, &layoutInfo, nullptr, &pPipelineLayout->descriptorSetLayout) != VK_SUCCESS)
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateDescriptorSetLayout failed for the optical flow pipeline");
    }

    // allocate descriptor sets
    pPipelineLayout->descriptorSetIndex = 0;
    for (uint32_t i = 0; i < (FFX_MAX_QUEUED_FRAMES * MAX_PIPELINE_USAGE_PER_FRAME); i++)
    {
        VkDescriptorSetAllocateInfo allocateInfo = {};
        allocateInfo.sType                       = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocateInfo.descriptorPool              = backendContext->descriptorPool;
        allocateInfo.descriptorSetCount          = 1;
        allocateInfo.pSetLayouts                 = &pPipelineLayout->descriptorSetLayout;

        // If you are getting a crash here, your bindings don't match the ones declared in the descriptor set.
        // Check your sampler descriptions and if they correctly match the ones in your shader.
        if (VulkanWrapper().vkAllocateDescriptorSets(backendContext->device, &allocateInfo, &pPipelineLayout->descriptorSets[i]) != VK_SUCCESS)
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkAllocateDescriptorSets failed for the optical flow pipeline");
        }
    }

    VkDescriptorSetLayout layouts[MAX_DESCRIPTOR_SET_LAYOUTS];
    uint32_t              layoutCount = 0;
    layouts[layoutCount++]            = pPipelineLayout->descriptorSetLayout;

    // TODO: do not consider bindless resources

    // create the pipeline layout
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
    pipelineLayoutInfo.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount         = layoutCount;
    pipelineLayoutInfo.pSetLayouts            = layouts;
    pipelineLayoutInfo.pushConstantRangeCount = 0;
    pipelineLayoutInfo.pPushConstantRanges    = nullptr;

    if (VulkanWrapper().vkCreatePipelineLayout(backendContext->device, &pipelineLayoutInfo, nullptr, &pPipelineLayout->pipelineLayout) != VK_SUCCESS)
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreatePipelineLayout failed for the optical flow pipeline");
    }

    // set the root signature to pipeline
    outPipeline->rootSignature = reinterpret_cast<FfxRootSignature>(pPipelineLayout);
    outPipeline->cmdSignature  = nullptr;

    // Create the optical flow connectivity map
    //
    // A node connection specifies the role of a binding (eg. search, reference, flow etc.)
    std::vector<VkDataGraphPipelineSingleNodeConnectionARM> opticalFlowConnections;
    // A resource info specifies the descriptor set / binding of a resource
    std::vector<VkDataGraphPipelineResourceInfoARM> resourceInfos;
    // An image resource info specifies image layout, attached to the corresponding resource info
    std::vector<VkDataGraphPipelineResourceInfoImageLayoutARM> resourceImageInfos;

    const uint32_t totalTextures = srvBindingCount + uavBindingCount;
    opticalFlowConnections.reserve(totalTextures);
    resourceInfos.reserve(totalTextures);
    resourceImageInfos.reserve(totalTextures);

    uint32_t flattenedSrvTextureCount = 0;

    for (uint32_t srvIndex = 0; srvIndex < srvBindingCount; ++srvIndex)
    {
        const uint32_t binding   = srvBindings[srvIndex];
        const uint32_t bindCount = srvBindCounts[srvIndex];
        const uint32_t set       = srvSets[srvIndex];

        // Note: for now we only support 1 descriptor set
        FFX_ASSERT(set == 0);

        // Note: we currently only support 1 resource per VkDataGraphPipelineResourceInfoARM, so make sure it is only 1.
        // We might support arrays in the future so please check the latest spec if you need this functionality.
        FFX_ASSERT(bindCount == 1);

        // Set up internal state so we know how to bind the textures in the pipeline later...

        uint32_t idx                                    = flattenedSrvTextureCount++;
        outPipeline->srvTextureBindings[idx].slotIndex  = binding;
        outPipeline->srvTextureBindings[idx].arrayIndex = 0;
        outPipeline->srvTextureBindings[idx].bindSet    = set;
        ffxCopyBoundedString(outPipeline->srvTextureBindings[idx].name, srvNames[srvIndex]);

        // ... Then set up the optical flow connectivity map...

        opticalFlowConnections.emplace_back(VkDataGraphPipelineSingleNodeConnectionARM{
            VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_SINGLE_NODE_CONNECTION_ARM,
            nullptr,
            set,
            binding,
            ffxGetVkOpticalFlowConnectionType(srvConnectionTypes[srvIndex]),  // connection type
        });

        // ... And finally the data graph resource infos

        resourceImageInfos.emplace_back(VkDataGraphPipelineResourceInfoImageLayoutARM{
            VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_RESOURCE_INFO_IMAGE_LAYOUT_ARM,
            nullptr,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,  // srv
        });

        resourceInfos.emplace_back(VkDataGraphPipelineResourceInfoARM{
            VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_RESOURCE_INFO_ARM,
            nullptr,
            set,
            binding,
            0,  // arrayElement, we already know that bindCount == 1 so we hardcode 0 here
        });
    }

    outPipeline->srvTextureCount = flattenedSrvTextureCount;
    FFX_ASSERT(outPipeline->srvTextureCount < FFX_MAX_NUM_SRVS);

    uint32_t flattenedUavTextureCount = 0;

    for (uint32_t uavIndex = 0; uavIndex < uavBindingCount; ++uavIndex)
    {
        const uint32_t binding   = uavBindings[uavIndex];
        const uint32_t bindCount = uavBindCounts[uavIndex];
        const uint32_t set       = uavSets[uavIndex];
        // Note: for now we only support 1 descriptor set
        FFX_ASSERT(set == 0);

        // Note: we currently only support 1 resource per VkDataGraphPipelineResourceInfoARM, so make sure it is only 1.
        // We might support arrays in the future so please check the latest spec if you need this functionality.
        FFX_ASSERT(bindCount == 1);

        // Set up internal state so we know how to bind the textures in the pipeline later...

        uint32_t idx                                    = flattenedUavTextureCount++;
        outPipeline->uavTextureBindings[idx].slotIndex  = binding;
        outPipeline->uavTextureBindings[idx].arrayIndex = 0;
        outPipeline->uavTextureBindings[idx].bindSet    = set;
        ffxCopyBoundedString(outPipeline->uavTextureBindings[idx].name, uavNames[uavIndex]);

        // ... Then set up the optical flow connectivity map...

        opticalFlowConnections.emplace_back(VkDataGraphPipelineSingleNodeConnectionARM{
            VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_SINGLE_NODE_CONNECTION_ARM,
            nullptr,
            set,
            binding,
            ffxGetVkOpticalFlowConnectionType(uavConnectionTypes[uavIndex]),  // connection type
        });

        // ... And finally the data graph resource infos

        resourceImageInfos.emplace_back(VkDataGraphPipelineResourceInfoImageLayoutARM{
            VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_RESOURCE_INFO_IMAGE_LAYOUT_ARM,
            nullptr,
            VK_IMAGE_LAYOUT_GENERAL,  // uav
        });

        resourceInfos.emplace_back(VkDataGraphPipelineResourceInfoARM{
            VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_RESOURCE_INFO_ARM,
            nullptr,
            set,
            binding,
            0,  // arrayElement, we already know that bindCount == 1 so we hardcode 0 here
        });
    }

    // Pushing back into resourceImageInfo even if it has been .reserve()'d results in a reallocation, therefore
    // the pointers get invalidated...
    // TODO: There should be a way to guarantee we are not ever reallocating and the .pNext values stay valid,
    // so we don't need to do these second loops.
    for (uint32_t srvIndex = 0; srvIndex < srvBindingCount; ++srvIndex)
    {
        resourceInfos[srvIndex].pNext = &resourceImageInfos[srvIndex];
    }

    for (uint32_t uavIndex = 0; uavIndex < uavBindingCount; ++uavIndex)
    {
        resourceInfos[uavIndex + flattenedSrvTextureCount].pNext = &resourceImageInfos[uavIndex + flattenedSrvTextureCount];
    }

    outPipeline->uavTextureCount = flattenedUavTextureCount;
    FFX_ASSERT(outPipeline->uavTextureCount < FFX_MAX_NUM_UAVS);
    outPipeline->srvTensorCount = 0;
    outPipeline->uavTensorCount = 0;

    pPipelineLayout->effectContextId = effectContextId;

    VkDataGraphPipelineSingleNodeCreateInfoARM connectivityMap{};
    connectivityMap.sType           = VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_SINGLE_NODE_CREATE_INFO_ARM;
    connectivityMap.pNext           = nullptr;
    connectivityMap.nodeType        = VK_DATA_GRAPH_PIPELINE_NODE_TYPE_OPTICAL_FLOW_ARM;
    connectivityMap.connectionCount = static_cast<uint32_t>(opticalFlowConnections.size());
    connectivityMap.pConnections    = opticalFlowConnections.data();

    // Optical flow configuration
    VkDataGraphOpticalFlowCreateFlagsARM ofFlags = 0;
    VkFormat                             image_format{VK_FORMAT_UNDEFINED};
    // cost map is optional, so default to valid format incase no cost map is specified
    VkFormat cost_format{VK_FORMAT_R16_UINT};
    VkFormat flow_format{VK_FORMAT_UNDEFINED};

    for (uint32_t i = 0; i < outPipeline->srvTextureCount; i++)
    {
        switch (srvConnectionTypes[i])
        {
        case FFX_OPTICAL_FLOW_CONNECTION_INPUT:
        {
            image_format = ffxGetVkFormatFromSurfaceFormat(srvFormats[i]);
            break;
        }
        case FFX_OPTICAL_FLOW_CONNECTION_HINT:
            ofFlags |= VK_DATA_GRAPH_OPTICAL_FLOW_CREATE_ENABLE_HINT_BIT_ARM;
            break;
        default:
            break;
        }
    }

    for (uint32_t i = 0; i < outPipeline->uavTextureCount; i++)
    {
        switch (uavConnectionTypes[i])
        {
        case FFX_OPTICAL_FLOW_CONNECTION_COST:
            cost_format = ffxGetVkFormatFromSurfaceFormat(uavFormats[i]);
            ofFlags |= VK_DATA_GRAPH_OPTICAL_FLOW_CREATE_ENABLE_COST_BIT_ARM;
            break;
        case FFX_OPTICAL_FLOW_CONNECTION_FLOW_VECTOR:
            flow_format = ffxGetVkFormatFromSurfaceFormat(uavFormats[i]);
            break;
        case FFX_OPTICAL_FLOW_CONNECTION_BACKWARD_FLOW_VECTOR:
        case FFX_OPTICAL_FLOW_CONNECTION_BACKWARD_COST:
            FFX_ASSERT_MESSAGE(false, "Backward flow/cost are no longer supported by VK_ARM_data_graph_optical_flow");
            break;
        default:
            break;
        }
    }

    VkDataGraphPipelineOpticalFlowCreateInfoARM ofCreateInfo{};
    ofCreateInfo.sType            = VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_OPTICAL_FLOW_CREATE_INFO_ARM;
    ofCreateInfo.pNext            = &connectivityMap;
    ofCreateInfo.width            = ofDesc.dimensions.width;
    ofCreateInfo.height           = ofDesc.dimensions.height;
    ofCreateInfo.imageFormat      = image_format;
    ofCreateInfo.flowVectorFormat = flow_format;
    ofCreateInfo.costFormat       = cost_format;
    ofCreateInfo.outputGridSize   = ffxGetVkOpticalFlowGridSize(ofDesc.gridSize);
    ofCreateInfo.hintGridSize     = ffxGetVkOpticalFlowGridSize(ofDesc.gridSize);
    ofCreateInfo.performanceLevel = ffxGetVkOpticalFlowPerformanceLevel(ofDesc.performanceLevel);
    ofCreateInfo.flags            = ofFlags;

    // create the data graph pipeline
    VkDataGraphPipelineCreateInfoARM pipelineCreateInfo = {
        VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_CREATE_INFO_ARM,
        &ofCreateInfo,
        0,                                            // flags
        pPipelineLayout->pipelineLayout,              // layout
        static_cast<uint32_t>(resourceInfos.size()),  // resourceInfoCount
        resourceInfos.data(),                         // pResourceInfos
    };

    VkPipeline     dataGraphPipeline = VK_NULL_HANDLE;
    const VkResult result            = VulkanWrapper().vkCreateDataGraphPipelinesARM(
        backendContext->device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &pipelineCreateInfo, nullptr, &dataGraphPipeline);
    if (result != VK_SUCCESS)
    {
        PrintBackendError(backendInterface, "vkCreateDataGraphPipelinesARM", result);
        return FFX_ERROR_BACKEND_API_ERROR;
    }

    // set the pipeline
    outPipeline->pipeline = reinterpret_cast<FfxPipeline>(dataGraphPipeline);

    // Setup the pipeline name
    ffxCopyBoundedString(outPipeline->name, name);

    const VkDataGraphPipelineSessionCreateInfoARM sessionCreateInfo = {VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_SESSION_CREATE_INFO_ARM,
                                                                       nullptr,
                                                                       VK_DATA_GRAPH_PIPELINE_SESSION_CREATE_OPTICAL_FLOW_CACHE_BIT_ARM,
                                                                       dataGraphPipeline};

    VkDataGraphPipelineSessionARM session;
    if (VulkanWrapper().vkCreateDataGraphPipelineSessionARM(backendContext->device, &sessionCreateInfo, nullptr, &session))
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkCreateDataGraphPipelineSessionARM failed for the optical flow pipeline");
    }

    outPipeline->session = reinterpret_cast<FfxDataGraphPipelineSession>(session);

    uint32_t                                               numRequiredBindPoints = 0;
    VkDataGraphPipelineSessionBindPointRequirementsInfoARM bindPointReqsInfo     = {
        VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_SESSION_BIND_POINT_REQUIREMENTS_INFO_ARM, nullptr, session};

    if (VulkanWrapper().vkGetDataGraphPipelineSessionBindPointRequirementsARM(backendContext->device, &bindPointReqsInfo, &numRequiredBindPoints, nullptr))
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "failed to query optical flow session bind point requirements");
    }

    std::vector<VkDataGraphPipelineSessionBindPointRequirementARM> bindPointRequirements(
        numRequiredBindPoints, VkDataGraphPipelineSessionBindPointRequirementARM{VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_SESSION_BIND_POINT_REQUIREMENT_ARM});
    if (VulkanWrapper().vkGetDataGraphPipelineSessionBindPointRequirementsARM(
            backendContext->device, &bindPointReqsInfo, &numRequiredBindPoints, bindPointRequirements.data()))
    {
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "failed to enumerate optical flow session bind points");
    }

    std::vector<SessionMemoryObjectRequirement> memoryObjectRequirements{};
    memoryObjectRequirements.reserve(numRequiredBindPoints);

    VkMemoryRequirements unionMemReq{};
    unionMemReq.size           = 0;
    unionMemReq.alignment      = 1;
    unionMemReq.memoryTypeBits = 0xFFFFFFFFu;
    bool hasMemoryBindPoint    = false;

    for (uint32_t i = 0; i < numRequiredBindPoints; ++i)
    {
        const auto& req = bindPointRequirements[i];

        if (req.bindPointType != VK_DATA_GRAPH_PIPELINE_SESSION_BIND_POINT_TYPE_MEMORY_ARM)
            continue;

        for (uint32_t objectIndex = 0; objectIndex < req.numObjects; ++objectIndex)
        {
            VkDataGraphPipelineSessionMemoryRequirementsInfoARM memReqInfo = {
                VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_SESSION_MEMORY_REQUIREMENTS_INFO_ARM, nullptr, session, req.bindPoint, objectIndex};
            VkMemoryRequirements2 memreqs = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, nullptr, {}};

            VulkanWrapper().vkGetDataGraphPipelineSessionMemoryRequirementsARM(backendContext->device, &memReqInfo, &memreqs);

            hasMemoryBindPoint    = true;
            unionMemReq.size      = (std::max)(unionMemReq.size, memreqs.memoryRequirements.size);
            unionMemReq.alignment = (std::max)(unionMemReq.alignment, memreqs.memoryRequirements.alignment);
            unionMemReq.memoryTypeBits &= memreqs.memoryRequirements.memoryTypeBits;
            memoryObjectRequirements.push_back(SessionMemoryObjectRequirement{req.bindPoint, objectIndex, memreqs.memoryRequirements, 0});
        }
    }

    if (!hasMemoryBindPoint)
    {
        FFX_ASSERT_MESSAGE(false, "Optical flow pipeline session has no memory bind points");
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "the optical flow pipeline session has no memory bind points");
    }

    if (unionMemReq.memoryTypeBits == 0)
    {
        FFX_ASSERT_MESSAGE(false, "Optical flow pipeline session memory bind points have incompatible memoryTypeBits");
        return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "the optical flow pipeline session has incompatible memory requirements");
    }

    auto alignUp = [](VkDeviceSize value, VkDeviceSize alignment) -> VkDeviceSize {
        if (alignment <= 1)
        {
            return value;
        }
        const VkDeviceSize remainder = value % alignment;
        return remainder == 0 ? value : (value + (alignment - remainder));
    };

    VkDeviceSize totalSessionMemorySize = 0;
    VkDeviceSize maxSessionAlignment    = 1;
    for (auto& req : memoryObjectRequirements)
    {
        totalSessionMemorySize = alignUp(totalSessionMemorySize, req.memoryRequirements.alignment);
        req.offset             = totalSessionMemorySize;
        totalSessionMemorySize += req.memoryRequirements.size;
        maxSessionAlignment = maxSessionAlignment > req.memoryRequirements.alignment ? maxSessionAlignment : req.memoryRequirements.alignment;
    }

    unionMemReq.size      = totalSessionMemorySize;
    unionMemReq.alignment = maxSessionAlignment;

    BackendContext_VK::Resource sessionMemoryResource = {};
    sessionMemoryResource.memoryProperties            = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const FfxErrorCode allocOfSessionResult = allocateDeviceMemory(backendContext, unionMemReq, sessionMemoryResource.memoryProperties, &sessionMemoryResource);
    if (allocOfSessionResult != FFX_OK)
    {
        return allocOfSessionResult;
    }

    pPipelineLayout->dataGraphSessionMemory     = sessionMemoryResource.deviceMemory;
    pPipelineLayout->dataGraphSessionMemorySize = unionMemReq.size;
    AddDataGraphMemoryUsage(effectContext.vramUsage, static_cast<uint64_t>(pPipelineLayout->dataGraphSessionMemorySize));

    for (const auto& req : memoryObjectRequirements)
    {
        const VkBindDataGraphPipelineSessionMemoryInfoARM bindInfo = {VK_STRUCTURE_TYPE_BIND_DATA_GRAPH_PIPELINE_SESSION_MEMORY_INFO_ARM,
                                                                      nullptr,
                                                                      session,
                                                                      req.bindPoint,
                                                                      req.objectIndex,
                                                                      pPipelineLayout->dataGraphSessionMemory,
                                                                      req.offset};
        if (VulkanWrapper().vkBindDataGraphPipelineSessionMemoryARM(backendContext->device, 1, &bindInfo))
        {
            return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "failed to bind data graph pipeline session memory");
        }
    }

    return FFX_OK;
}

FfxErrorCode DestroyPipelineVK(FfxInterface* backendInterface, FfxPipelineState* pipeline, FfxUInt32 effectContextId)
{
    FFX_ASSERT(backendInterface != nullptr);
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    if (!pipeline)
        return FFX_OK;

    // DATA GRAPH: `FfxPipelineState::session` is the Data Graph session handle (see FfxPipelineState in ffx_types.h).
    // Evidence in this backend:
    // - Set in CreateDataGraphPipelineVK via vkCreateDataGraphPipelineSessionARM.
    // - Used at dispatch time: vkCmdDispatchDataGraphARM(..., (VkDataGraphPipelineSessionARM)pipeline.session, ...).
    // Therefore it must be explicitly destroyed; otherwise internal allocations can survive until vkDestroyDevice.
    if (pipeline->session != VK_NULL_HANDLE)
    {
        VkDataGraphPipelineSessionARM session = reinterpret_cast<VkDataGraphPipelineSessionARM>(pipeline->session);
        VulkanWrapper().vkDestroyDataGraphPipelineSessionARM(backendContext->device, session, nullptr);
        pipeline->session = VK_NULL_HANDLE;
    }

    BackendContext_VK::PipelineLayout* pPipelineLayout = reinterpret_cast<BackendContext_VK::PipelineLayout*>(pipeline->rootSignature);

    // Graphics pipelines are owned by the layout cache, not by the pipeline state.
    VkPipeline vkPipeline = reinterpret_cast<VkPipeline>(pipeline->pipeline);
    if (pPipelineLayout && vkPipeline != VK_NULL_HANDLE)
    {
        for (const GraphicPipeline_VK& cached : pPipelineLayout->graphicsPipeline)
        {
            if (cached.handle == vkPipeline)
            {
                vkPipeline = VK_NULL_HANDLE;
                break;
            }
        }
    }
    if (vkPipeline != VK_NULL_HANDLE)
        VulkanWrapper().vkDestroyPipeline(backendContext->device, vkPipeline, VK_NULL_HANDLE);
    pipeline->pipeline = VK_NULL_HANDLE;

    // Zero out the cmd signature
    pipeline->cmdSignature = nullptr;

    // Destroy the pipeline layout
    if (pPipelineLayout)
    {
        if (pPipelineLayout->dataGraphSessionMemory != VK_NULL_HANDLE)
        {
            BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[pPipelineLayout->effectContextId];
            RemoveDataGraphMemoryUsage(effectContext.vramUsage, static_cast<uint64_t>(pPipelineLayout->dataGraphSessionMemorySize));
            VulkanWrapper().vkFreeMemory(backendContext->device, pPipelineLayout->dataGraphSessionMemory, nullptr);
            pPipelineLayout->dataGraphSessionMemory     = VK_NULL_HANDLE;
            pPipelineLayout->dataGraphSessionMemorySize = 0;
        }

        // Descriptor set layout
        if (pPipelineLayout->pipelineLayout != VK_NULL_HANDLE)
        {
            VulkanWrapper().vkDestroyPipelineLayout(backendContext->device, pPipelineLayout->pipelineLayout, VK_NULL_HANDLE);
            pPipelineLayout->pipelineLayout = VK_NULL_HANDLE;
        }

        // Descriptor sets
        for (uint32_t i = 0; i < FFX_MAX_QUEUED_FRAMES * MAX_PIPELINE_USAGE_PER_FRAME; i++)
        {
            if (pPipelineLayout->descriptorSets[i] != VK_NULL_HANDLE)
                VulkanWrapper().vkFreeDescriptorSets(backendContext->device, backendContext->descriptorPool, 1, &pPipelineLayout->descriptorSets[i]);
        }

        // Descriptor set layout
        if (pPipelineLayout->descriptorSetLayout != VK_NULL_HANDLE)
        {
            VulkanWrapper().vkDestroyDescriptorSetLayout(backendContext->device, pPipelineLayout->descriptorSetLayout, VK_NULL_HANDLE);
            pPipelineLayout->descriptorSetLayout = VK_NULL_HANDLE;
        }

        // Samplers
        for (uint32_t currentSamplerIndex = 0; currentSamplerIndex < FFX_MAX_SAMPLERS; ++currentSamplerIndex)
        {
            if (pPipelineLayout->samplers[currentSamplerIndex] != VK_NULL_HANDLE)
            {
                VulkanWrapper().vkDestroySampler(backendContext->device, pPipelineLayout->samplers[currentSamplerIndex], VK_NULL_HANDLE);
                pPipelineLayout->samplers[currentSamplerIndex] = VK_NULL_HANDLE;
            }
        }

        for (FfxUInt32 i = 0; i < MAX_IMAGE_VIEW_COUNT; i++)
        {
            if (pPipelineLayout->imageView[i].handle != VK_NULL_HANDLE)
            {
                VulkanWrapper().vkDestroyImageView(backendContext->device, pPipelineLayout->imageView[i].handle, VK_NULL_HANDLE);
            }
        }

        for (FfxUInt32 i = 0; i < MAX_FRAME_BUFFER_COUNT; i++)
        {
            if (pPipelineLayout->frameBuffer[i].handle != VK_NULL_HANDLE)
            {
                VulkanWrapper().vkDestroyFramebuffer(backendContext->device, pPipelineLayout->frameBuffer[i].handle, VK_NULL_HANDLE);
            }
        }

        for (FfxUInt32 i = 0; i < MAX_RENDER_PASS_COUNT; i++)
        {
            if (pPipelineLayout->renderPass[i].handle != VK_NULL_HANDLE)
            {
                VulkanWrapper().vkDestroyRenderPass(backendContext->device, pPipelineLayout->renderPass[i].handle, VK_NULL_HANDLE);
            }
        }

        for (FfxUInt32 i = 0; i < MAX_GRAPHICS_PIPELINE_COUNT; i++)
        {
            if (pPipelineLayout->graphicsPipeline[i].handle != VK_NULL_HANDLE)
            {
                VulkanWrapper().vkDestroyPipeline(backendContext->device, pPipelineLayout->graphicsPipeline[i].handle, VK_NULL_HANDLE);
            }
        }

        if (pPipelineLayout->fragShaderModule != VK_NULL_HANDLE)
        {
            VulkanWrapper().vkDestroyShaderModule(backendContext->device, pPipelineLayout->fragShaderModule, nullptr);
        }

        if (pPipelineLayout->vertShaderModule != VK_NULL_HANDLE)
        {
            VulkanWrapper().vkDestroyShaderModule(backendContext->device, pPipelineLayout->vertShaderModule, nullptr);
        }

        *pPipelineLayout        = {};
        pipeline->rootSignature = nullptr;
    }

    return FFX_OK;
}

FfxErrorCode ScheduleGpuJobVK(FfxInterface* backendInterface, const FfxGpuJobDescription* job)
{
    FFX_ASSERT(NULL != backendInterface);
    FFX_ASSERT(NULL != job);

    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    if (backendContext->gpuJobCount >= FFX_MAX_GPU_JOBS)
        return ffxLogError(FFX_ERROR_INSUFFICIENT_MEMORY, "the GPU job queue is full");

    backendContext->pGpuJobs[backendContext->gpuJobCount] = *job;
    backendContext->gpuJobCount++;

    return FFX_OK;
}

// Uploads pass constant buffers via the registered custom allocator (invoked unlocked) or
// FallbackConstantAllocator, validating handles and minUniformBufferOffsetAlignment before binding.
static FfxErrorCode allocateConstantBufferDescriptorsVK(BackendContext_VK*       backendContext,
                                                        uint32_t                 constCount,
                                                        const FfxConstantBuffer* constantBuffers,
                                                        VkDescriptorBufferInfo (&outBufferInfos)[FFX_MAX_NUM_CONST_BUFFERS])
{
    if (constCount > FFX_MAX_NUM_CONST_BUFFERS)
    {
        return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "constant buffer count exceeds FFX_MAX_NUM_CONST_BUFFERS");
    }

    FfxConstantBufferAllocator customAllocator = nullptr;
    if (constCount > 0)
    {
        std::lock_guard<std::mutex> cbLock{backendContext->uniformBufferMutex};
        customAllocator = backendContext->fpConstantAllocator;
    }

    for (uint32_t i = 0; i < constCount; ++i)
    {
        const FfxConstantBuffer& constantBuffer = constantBuffers[i];
        if (constantBuffer.data == nullptr || constantBuffer.num32BitEntries == 0)
        {
            return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "constant buffer data must be non-null and non-empty");
        }

        const uint64_t     dataSize64 = static_cast<uint64_t>(constantBuffer.num32BitEntries) * sizeof(uint32_t);
        const VkDeviceSize dataSize   = static_cast<VkDeviceSize>(dataSize64);
        if (backendContext->uniformBufferMaxRange > 0 && dataSize > backendContext->uniformBufferMaxRange)
        {
            return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "constant buffer size exceeds maxUniformBufferRange");
        }

        FfxErrorCode                fallbackError = FFX_OK;
        const FfxConstantAllocation allocation    = customAllocator ? customAllocator(constantBuffer.data, dataSize64)
                                                                 : backendContext->FallbackConstantAllocator(constantBuffer.data, dataSize64, &fallbackError);

        const VkBuffer     buffer = static_cast<VkBuffer>(allocation.resource.resource);
        const VkDeviceSize offset = static_cast<VkDeviceSize>(allocation.handle);

        if (buffer == VK_NULL_HANDLE)
        {
            if (!customAllocator && fallbackError == FFX_ERROR_BACKEND_API_ERROR)
            {
                return ffxLogError(FFX_ERROR_BACKEND_API_ERROR, "vkFlushMappedMemoryRanges failed for constant buffer");
            }
            if (!customAllocator && fallbackError != FFX_OK)
            {
                return ffxLogError(fallbackError, "failed to allocate uniform buffer memory for constant buffer");
            }
            return ffxLogError(FFX_ERROR_INSUFFICIENT_MEMORY, "failed to allocate uniform buffer memory for constant buffer");
        }

        if (backendContext->minUniformBufferOffsetAlignment > 0 && (offset % backendContext->minUniformBufferOffsetAlignment) != 0)
        {
            return ffxLogError(FFX_ERROR_INVALID_ALIGNMENT, "constant buffer allocation offset violates minUniformBufferOffsetAlignment");
        }

        outBufferInfos[i].buffer = buffer;
        outBufferInfos[i].offset = offset;
        outBufferInfos[i].range  = dataSize;
    }

    return FFX_OK;
}

static FfxErrorCode executeGpuJobCompute(BackendContext_VK*    backendContext,
                                         FfxGpuJobDescription* job,
                                         VkCommandBuffer       vkCommandBuffer,
                                         FfxUInt32             effectContextId)
{
    BackendContext_VK::PipelineLayout* pipelineLayout = reinterpret_cast<BackendContext_VK::PipelineLayout*>(job->computeJobDescriptor.pipeline.rootSignature);

    VkDescriptorBufferInfo constantBufferInfos[FFX_MAX_NUM_CONST_BUFFERS] = {};
    FFX_VALIDATE(
        allocateConstantBufferDescriptorsVK(backendContext, job->computeJobDescriptor.pipeline.constCount, job->computeJobDescriptor.cbs, constantBufferInfos));

    // bind texture & buffer UAVs (note the binding order here MUST match the root signature mapping order from CreatePipeline!)
    uint32_t             descriptorWriteIndex = 0;
    VkWriteDescriptorSet writeDescriptorSets[FFX_MAX_RESOURCE_COUNT];

    // These MUST be initialized
    uint32_t              imageDescriptorIndex = 0;
    VkDescriptorImageInfo imageDescriptorInfos[FFX_MAX_RESOURCE_COUNT];
    for (int i = 0; i < FFX_MAX_RESOURCE_COUNT; ++i)
        imageDescriptorInfos[i] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};

    // These MUST be initialized
    uint32_t               bufferDescriptorIndex = 0;
    VkDescriptorBufferInfo bufferDescriptorInfos[FFX_MAX_RESOURCE_COUNT];
    for (int i = 0; i < FFX_MAX_RESOURCE_COUNT; ++i)
        bufferDescriptorInfos[i] = {VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};

    // bind texture UAVs
    for (uint32_t currentPipelineUavIndex = 0; currentPipelineUavIndex < job->computeJobDescriptor.pipeline.uavTextureCount; ++currentPipelineUavIndex)
    {
        FfxTextureUAV& textureUAV = job->computeJobDescriptor.uavTextures[currentPipelineUavIndex];

        // continue if this is a null resource.
        if (job->computeJobDescriptor.uavTextures[currentPipelineUavIndex].resource.internalIndex == 0)
            continue;

        addBarrier(backendContext, vkCommandBuffer, &textureUAV.resource, FFX_RESOURCE_STATE_COMPUTE_UAV);

        const FfxResourceBinding binding = job->computeJobDescriptor.pipeline.uavTextureBindings[currentPipelineUavIndex];

        // where to bind it
        const uint32_t currentUavResourceIndex = job->computeJobDescriptor.pipeline.uavTextureBindings[currentPipelineUavIndex].slotIndex;

        // source: UAV of resource to bind
        const uint32_t resourceIndex = textureUAV.resource.internalIndex;
        uint32_t       mipOffset     = textureUAV.mip;
        if (textureUAV.mip >= backendContext->pResources[resourceIndex].resourceDescription.mipCount)
            mipOffset = backendContext->pResources[resourceIndex].resourceDescription.mipCount - 1;
        const uint32_t uavViewIndex = backendContext->pResources[resourceIndex].uavViewIndex + mipOffset;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writeDescriptorSets[descriptorWriteIndex].pImageInfo      = &imageDescriptorInfos[imageDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = binding.slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = binding.arrayIndex;

        imageDescriptorInfos[imageDescriptorIndex]             = {};
        imageDescriptorInfos[imageDescriptorIndex].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        imageDescriptorInfos[imageDescriptorIndex].imageView   = backendContext->pResourceViews[uavViewIndex].imageView;

        imageDescriptorIndex++;
        descriptorWriteIndex++;
    }

    // bind buffer UAVs
    for (uint32_t currentPipelineUavIndex = 0; currentPipelineUavIndex < job->computeJobDescriptor.pipeline.uavBufferCount; ++currentPipelineUavIndex)
    {
        FfxBufferUAV& bufferUAV = job->computeJobDescriptor.uavBuffers[currentPipelineUavIndex];

        // continue if this is a null resource.
        if (job->computeJobDescriptor.uavBuffers[currentPipelineUavIndex].resource.internalIndex == 0)
            continue;

        addBarrier(backendContext, vkCommandBuffer, &bufferUAV.resource, FFX_RESOURCE_STATE_COMPUTE_UAV);

        const FfxResourceBinding binding = job->computeJobDescriptor.pipeline.uavBufferBindings[currentPipelineUavIndex];

        // source: UAV of buffer to bind
        const uint32_t resourceIndex = bufferUAV.resource.internalIndex;

        // where to bind it
        const uint32_t currentUavResourceIndex = job->computeJobDescriptor.pipeline.uavBufferBindings[currentPipelineUavIndex].slotIndex;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writeDescriptorSets[descriptorWriteIndex].pBufferInfo     = &bufferDescriptorInfos[bufferDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = binding.slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = binding.arrayIndex;

        bufferDescriptorInfos[bufferDescriptorIndex] = {};

        const auto& backendResource = backendContext->pResources[resourceIndex];
        const bool  isTensor        = (backendResource.resourceDescription.type == FFX_RESOURCE_TYPE_TENSOR);
        const bool  isBufferAliased = ((backendResource.resourceDescription.flags & FFX_RESOURCE_FLAGS_BUFFER_ALIASED) == FFX_RESOURCE_FLAGS_BUFFER_ALIASED);
        if (isBufferAliased)
        {
            bufferDescriptorInfos[bufferDescriptorIndex].buffer =
                isTensor ? backendResource.aliasedTensorBufferResource : backendResource.aliasedBufferResource;
            bufferDescriptorInfos[bufferDescriptorIndex].range = VK_WHOLE_SIZE;
        }
        else
        {
            bufferDescriptorInfos[bufferDescriptorIndex].buffer = backendResource.bufferResource;
            bufferDescriptorInfos[bufferDescriptorIndex].range  = bufferUAV.size > 0 ? bufferUAV.size : backendResource.resourceDescription.size;
        }
        bufferDescriptorInfos[bufferDescriptorIndex].offset = bufferUAV.offset;

        bufferDescriptorIndex++;
        descriptorWriteIndex++;
    }

    // bind texture SRVs
    for (uint32_t currentPipelineSrvIndex = 0; currentPipelineSrvIndex < job->computeJobDescriptor.pipeline.srvTextureCount; ++currentPipelineSrvIndex)
    {
        FfxTextureSRV& textureSRV = job->computeJobDescriptor.srvTextures[currentPipelineSrvIndex];

        // continue if this is a null resource.
        if (job->computeJobDescriptor.srvTextures[currentPipelineSrvIndex].resource.internalIndex == 0)
            continue;

        addBarrier(backendContext, vkCommandBuffer, &textureSRV.resource, FFX_RESOURCE_STATE_COMPUTE_READ);

        const FfxResourceBinding binding = job->computeJobDescriptor.pipeline.srvTextureBindings[currentPipelineSrvIndex];

        // where to bind it
        const uint32_t currentSrvResourceIndex = job->computeJobDescriptor.pipeline.srvTextureBindings[currentPipelineSrvIndex].slotIndex;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writeDescriptorSets[descriptorWriteIndex].pImageInfo      = &imageDescriptorInfos[imageDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = binding.slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = binding.arrayIndex;

        const uint32_t resourceIndex = textureSRV.resource.internalIndex;
        const uint32_t srvViewIndex  = backendContext->pResources[resourceIndex].srvViewIndex;

        imageDescriptorInfos[imageDescriptorIndex]             = {};
        imageDescriptorInfos[imageDescriptorIndex].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        imageDescriptorInfos[imageDescriptorIndex].imageView   = backendContext->pResourceViews[srvViewIndex].imageView;

        imageDescriptorIndex++;
        descriptorWriteIndex++;
    }

    // bind buffer SRVs
    for (uint32_t currentPipelineSrvIndex = 0; currentPipelineSrvIndex < job->computeJobDescriptor.pipeline.srvBufferCount; ++currentPipelineSrvIndex)
    {
        FfxBufferSRV& bufferSRV = job->computeJobDescriptor.srvBuffers[currentPipelineSrvIndex];

        // continue if this is a null resource.
        if (job->computeJobDescriptor.srvBuffers[currentPipelineSrvIndex].resource.internalIndex == 0)
            continue;

        addBarrier(backendContext, vkCommandBuffer, &bufferSRV.resource, FFX_RESOURCE_STATE_COMPUTE_READ);

        const FfxResourceBinding binding = job->computeJobDescriptor.pipeline.srvBufferBindings[currentPipelineSrvIndex];

        // source: SRV of buffer to bind
        const uint32_t resourceIndex = bufferSRV.resource.internalIndex;

        // where to bind it
        const uint32_t currentSrvResourceIndex = job->computeJobDescriptor.pipeline.srvBufferBindings[currentPipelineSrvIndex].slotIndex;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writeDescriptorSets[descriptorWriteIndex].pBufferInfo     = &bufferDescriptorInfos[bufferDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = binding.slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = binding.arrayIndex;

        bufferDescriptorInfos[bufferDescriptorIndex] = {};

        const auto& backendResource = backendContext->pResources[resourceIndex];
        const bool  isTensor        = (backendResource.resourceDescription.type == FFX_RESOURCE_TYPE_TENSOR);
        const bool  isBufferAliased = ((backendResource.resourceDescription.flags & FFX_RESOURCE_FLAGS_BUFFER_ALIASED) == FFX_RESOURCE_FLAGS_BUFFER_ALIASED);

        if (isBufferAliased)
        {
            bufferDescriptorInfos[bufferDescriptorIndex].buffer =
                isTensor ? backendResource.aliasedTensorBufferResource : backendResource.aliasedBufferResource;
            bufferDescriptorInfos[bufferDescriptorIndex].range = VK_WHOLE_SIZE;
        }
        else
        {
            bufferDescriptorInfos[bufferDescriptorIndex].buffer = backendResource.bufferResource;
            bufferDescriptorInfos[bufferDescriptorIndex].range  = bufferSRV.size > 0 ? bufferSRV.size : backendResource.resourceDescription.size;
        }
        bufferDescriptorInfos[bufferDescriptorIndex].offset = bufferSRV.offset;

        bufferDescriptorIndex++;
        descriptorWriteIndex++;
    }

    uint32_t                      tensorDescriptorIndex = 0;
    VkWriteDescriptorSetTensorARM tensorDescriptorInfos[FFX_MAX_RESOURCE_COUNT];
    for (int i = 0; i < FFX_MAX_RESOURCE_COUNT; ++i)
        tensorDescriptorInfos[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_TENSOR_ARM, nullptr};

    // bind tensor UAVs
    for (uint32_t currentPipelineUavIndex = 0; currentPipelineUavIndex < job->computeJobDescriptor.pipeline.uavTensorCount; ++currentPipelineUavIndex)
    {
        FfxTensor& tensor = job->computeJobDescriptor.uavTensors[currentPipelineUavIndex];

        // continue if this is a null resource.
        if (tensor.resource.internalIndex == 0)
            continue;

        addBarrier(backendContext, vkCommandBuffer, &tensor.resource, FFX_RESOURCE_STATE_COMPUTE_UAV);

        const FfxResourceBinding binding = job->computeJobDescriptor.pipeline.uavTensorBindings[currentPipelineUavIndex];

        const uint32_t resourceIndex   = job->computeJobDescriptor.uavTensors[currentPipelineUavIndex].resource.internalIndex;
        const uint32_t tensorViewIndex = backendContext->pResources[resourceIndex].tensorViewIndex;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].pNext           = &tensorDescriptorInfos[tensorDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_TENSOR_ARM;
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = binding.slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = binding.arrayIndex;

        tensorDescriptorInfos[tensorDescriptorIndex].tensorViewCount = 1;
        tensorDescriptorInfos[tensorDescriptorIndex].pTensorViews    = &backendContext->pResourceViews[tensorViewIndex].tensorView;

        tensorDescriptorIndex++;
        descriptorWriteIndex++;
    }

    // bind tensor SRVs
    for (uint32_t currentPipelineSrvIndex = 0; currentPipelineSrvIndex < job->computeJobDescriptor.pipeline.srvTensorCount; ++currentPipelineSrvIndex)
    {
        FfxTensor& tensor = job->computeJobDescriptor.srvTensors[currentPipelineSrvIndex];

        // continue if this is a null resource.
        if (tensor.resource.internalIndex == 0)
            continue;

        addBarrier(backendContext, vkCommandBuffer, &tensor.resource, FFX_RESOURCE_STATE_COMPUTE_READ);

        const FfxResourceBinding binding = job->computeJobDescriptor.pipeline.srvTensorBindings[currentPipelineSrvIndex];

        const uint32_t resourceIndex   = job->computeJobDescriptor.srvTensors[currentPipelineSrvIndex].resource.internalIndex;
        const uint32_t tensorViewIndex = backendContext->pResources[resourceIndex].tensorViewIndex;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].pNext           = &tensorDescriptorInfos[tensorDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_TENSOR_ARM;
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = binding.slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = binding.arrayIndex;

        tensorDescriptorInfos[tensorDescriptorIndex].tensorViewCount = 1;
        tensorDescriptorInfos[tensorDescriptorIndex].pTensorViews    = &backendContext->pResourceViews[tensorViewIndex].tensorView;

        tensorDescriptorIndex++;
        descriptorWriteIndex++;
    }

    // update uniform buffers
    for (uint32_t currentRootConstantIndex = 0; currentRootConstantIndex < job->computeJobDescriptor.pipeline.constCount; ++currentRootConstantIndex)
    {
        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writeDescriptorSets[descriptorWriteIndex].pBufferInfo     = &bufferDescriptorInfos[bufferDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding = job->computeJobDescriptor.pipeline.constantBufferBindings[currentRootConstantIndex].slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = 0;

        bufferDescriptorInfos[bufferDescriptorIndex] = constantBufferInfos[currentRootConstantIndex];

        bufferDescriptorIndex++;
        descriptorWriteIndex++;
    }

    // If we are dispatching indirectly, transition the argument resource to indirect argument
    if (job->computeJobDescriptor.pipeline.cmdSignature)
    {
        addBarrier(backendContext, vkCommandBuffer, &job->computeJobDescriptor.cmdArgument, FFX_RESOURCE_STATE_INDIRECT_ARGUMENT);
    }

    // insert all the barriers
    flushBarriers(backendContext, vkCommandBuffer);

    // update all uavs and srvs
    VulkanWrapper().vkUpdateDescriptorSets(backendContext->device, descriptorWriteIndex, writeDescriptorSets, 0, nullptr);

    // bind pipeline
    VulkanWrapper().vkCmdBindPipeline(
        vkCommandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, reinterpret_cast<VkPipeline>(job->computeJobDescriptor.pipeline.pipeline));

    // bind descriptor sets
    {
        VulkanWrapper().vkCmdBindDescriptorSets(vkCommandBuffer,
                                                VK_PIPELINE_BIND_POINT_COMPUTE,
                                                pipelineLayout->pipelineLayout,
                                                0,
                                                1,
                                                &pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex],
                                                0,
                                                nullptr);

        BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[effectContextId];

        if (job->computeJobDescriptor.pipeline.staticTextureSrvCount > 0)
            VulkanWrapper().vkCmdBindDescriptorSets(vkCommandBuffer,
                                                    VK_PIPELINE_BIND_POINT_COMPUTE,
                                                    pipelineLayout->pipelineLayout,
                                                    pipelineLayout->staticTextureSrvSet,
                                                    1,
                                                    &effectContext.bindlessTextureSrvDescriptorSet,
                                                    0,
                                                    nullptr);

        if (job->computeJobDescriptor.pipeline.staticBufferSrvCount > 0)
            VulkanWrapper().vkCmdBindDescriptorSets(vkCommandBuffer,
                                                    VK_PIPELINE_BIND_POINT_COMPUTE,
                                                    pipelineLayout->pipelineLayout,
                                                    pipelineLayout->staticBufferSrvSet,
                                                    1,
                                                    &effectContext.bindlessBufferSrvDescriptorSet,
                                                    0,
                                                    nullptr);

        if (job->computeJobDescriptor.pipeline.staticTextureUavCount > 0)
            VulkanWrapper().vkCmdBindDescriptorSets(vkCommandBuffer,
                                                    VK_PIPELINE_BIND_POINT_COMPUTE,
                                                    pipelineLayout->pipelineLayout,
                                                    pipelineLayout->staticTextureUavSet,
                                                    1,
                                                    &effectContext.bindlessTextureUavDescriptorSet,
                                                    0,
                                                    nullptr);

        if (job->computeJobDescriptor.pipeline.staticBufferUavCount > 0)
            VulkanWrapper().vkCmdBindDescriptorSets(vkCommandBuffer,
                                                    VK_PIPELINE_BIND_POINT_COMPUTE,
                                                    pipelineLayout->pipelineLayout,
                                                    pipelineLayout->staticBufferUavSet,
                                                    1,
                                                    &effectContext.bindlessBufferUavDescriptorSet,
                                                    0,
                                                    nullptr);
    }

    // Dispatch (or dispatch indirect)
    if (job->computeJobDescriptor.pipeline.cmdSignature)
    {
        const uint32_t resourceIndex = job->computeJobDescriptor.cmdArgument.internalIndex;
        VkBuffer       buffer        = backendContext->pResources[resourceIndex].bufferResource;
        VulkanWrapper().vkCmdDispatchIndirect(vkCommandBuffer, buffer, job->computeJobDescriptor.cmdArgumentOffset);
    }
    else
    {
        VulkanWrapper().vkCmdDispatch(
            vkCommandBuffer, job->computeJobDescriptor.dimensions[0], job->computeJobDescriptor.dimensions[1], job->computeJobDescriptor.dimensions[2]);
    }

    // move to another descriptor set for the next compute render job so that we don't overwrite descriptors in-use
    ++pipelineLayout->descriptorSetIndex;
    if (pipelineLayout->descriptorSetIndex >= (FFX_MAX_QUEUED_FRAMES * MAX_PIPELINE_USAGE_PER_FRAME))
        pipelineLayout->descriptorSetIndex = 0;

    return FFX_OK;
}

static FfxErrorCode executeGpuJobFragment(BackendContext_VK*    backendContext,
                                          FfxGpuJobDescription* job,
                                          VkCommandBuffer       vkCommandBuffer,
                                          FfxLogMessageCallback callback)
{
    BackendContext_VK::PipelineLayout* pipelineLayout = reinterpret_cast<BackendContext_VK::PipelineLayout*>(job->fragmentJobDescriptor.pipeline.rootSignature);

    VkDescriptorBufferInfo constantBufferInfos[FFX_MAX_NUM_CONST_BUFFERS] = {};
    FFX_VALIDATE(allocateConstantBufferDescriptorsVK(
        backendContext, job->fragmentJobDescriptor.pipeline.constCount, job->fragmentJobDescriptor.cbs, constantBufferInfos));

    // bind texture & buffer UAVs (note the binding order here MUST match the root signature mapping order from CreatePipeline!)
    uint32_t             descriptorWriteIndex = 0;
    VkWriteDescriptorSet writeDescriptorSets[FFX_MAX_RESOURCE_COUNT];

    // These MUST be initialized
    uint32_t              imageDescriptorIndex = 0;
    VkDescriptorImageInfo imageDescriptorInfos[FFX_MAX_RESOURCE_COUNT];
    for (int i = 0; i < FFX_MAX_RESOURCE_COUNT; ++i)
        imageDescriptorInfos[i] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};

    // These MUST be initialized
    uint32_t               bufferDescriptorIndex = 0;
    VkDescriptorBufferInfo bufferDescriptorInfos[FFX_MAX_RESOURCE_COUNT];
    for (int i = 0; i < FFX_MAX_RESOURCE_COUNT; ++i)
        bufferDescriptorInfos[i] = {VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};

    uint32_t                      tensorDescriptorIndex = 0;
    VkWriteDescriptorSetTensorARM tensorDescriptorInfos[FFX_MAX_RESOURCE_COUNT];
    for (int i = 0; i < FFX_MAX_RESOURCE_COUNT; ++i)
        tensorDescriptorInfos[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_TENSOR_ARM, nullptr};

    // bind texture UAVs
    for (uint32_t currentPipelineUavIndex = 0; currentPipelineUavIndex < job->fragmentJobDescriptor.pipeline.uavTextureCount; ++currentPipelineUavIndex)
    {
        FfxTextureUAV& textureUAV = job->fragmentJobDescriptor.uavTextures[currentPipelineUavIndex];

        // continue if this is a null resource.
        if (job->fragmentJobDescriptor.uavTextures[currentPipelineUavIndex].resource.internalIndex == 0)
            continue;

        addBarrier(backendContext, vkCommandBuffer, &textureUAV.resource, FFX_RESOURCE_STATE_PIXEL_UAV);

        const FfxResourceBinding binding = job->fragmentJobDescriptor.pipeline.uavTextureBindings[currentPipelineUavIndex];

        // where to bind it
        const uint32_t currentUavResourceIndex = job->fragmentJobDescriptor.pipeline.uavTextureBindings[currentPipelineUavIndex].slotIndex;

        // source: UAV of resource to bind
        const uint32_t resourceIndex = textureUAV.resource.internalIndex;
        uint32_t       mipOffset     = textureUAV.mip;
        if (textureUAV.mip >= backendContext->pResources[resourceIndex].resourceDescription.mipCount)
            mipOffset = backendContext->pResources[resourceIndex].resourceDescription.mipCount - 1;
        const uint32_t uavViewIndex = backendContext->pResources[resourceIndex].uavViewIndex + mipOffset;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writeDescriptorSets[descriptorWriteIndex].pImageInfo      = &imageDescriptorInfos[imageDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = binding.slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = binding.arrayIndex;

        imageDescriptorInfos[imageDescriptorIndex]             = {};
        imageDescriptorInfos[imageDescriptorIndex].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        imageDescriptorInfos[imageDescriptorIndex].imageView   = backendContext->pResourceViews[uavViewIndex].imageView;

        imageDescriptorIndex++;
        descriptorWriteIndex++;
    }

    // bind buffer UAVs
    for (uint32_t currentPipelineUavIndex = 0; currentPipelineUavIndex < job->fragmentJobDescriptor.pipeline.uavBufferCount; ++currentPipelineUavIndex)
    {
        FfxBufferUAV& bufferUAV = job->fragmentJobDescriptor.uavBuffers[currentPipelineUavIndex];

        // continue if this is a null resource.
        if (job->fragmentJobDescriptor.uavBuffers[currentPipelineUavIndex].resource.internalIndex == 0)
            continue;

        addBarrier(backendContext, vkCommandBuffer, &bufferUAV.resource, FFX_RESOURCE_STATE_PIXEL_UAV);

        const FfxResourceBinding binding = job->fragmentJobDescriptor.pipeline.uavBufferBindings[currentPipelineUavIndex];

        // source: UAV of buffer to bind
        const uint32_t resourceIndex = bufferUAV.resource.internalIndex;

        // where to bind it
        const uint32_t currentUavResourceIndex = job->fragmentJobDescriptor.pipeline.uavBufferBindings[currentPipelineUavIndex].slotIndex;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writeDescriptorSets[descriptorWriteIndex].pBufferInfo     = &bufferDescriptorInfos[bufferDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = binding.slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = binding.arrayIndex;

        bufferDescriptorInfos[bufferDescriptorIndex] = {};

        const auto& backendResource = backendContext->pResources[resourceIndex];
        const bool  isTensor        = (backendResource.resourceDescription.type == FFX_RESOURCE_TYPE_TENSOR);
        const bool  isBufferAliased = ((backendResource.resourceDescription.flags & FFX_RESOURCE_FLAGS_BUFFER_ALIASED) == FFX_RESOURCE_FLAGS_BUFFER_ALIASED);

        if (isBufferAliased)
        {
            bufferDescriptorInfos[bufferDescriptorIndex].buffer =
                isTensor ? backendResource.aliasedTensorBufferResource : backendResource.aliasedBufferResource;
            bufferDescriptorInfos[bufferDescriptorIndex].range = VK_WHOLE_SIZE;
        }
        else
        {
            bufferDescriptorInfos[bufferDescriptorIndex].buffer = backendResource.bufferResource;
            bufferDescriptorInfos[bufferDescriptorIndex].range  = bufferUAV.size > 0 ? bufferUAV.size : backendResource.resourceDescription.size;
        }

        bufferDescriptorInfos[bufferDescriptorIndex].offset = bufferUAV.offset;

        bufferDescriptorIndex++;
        descriptorWriteIndex++;
    }

    // bind texture SRVs
    for (uint32_t currentPipelineSrvIndex = 0; currentPipelineSrvIndex < job->fragmentJobDescriptor.pipeline.srvTextureCount; ++currentPipelineSrvIndex)
    {
        FfxTextureSRV& textureSRV = job->fragmentJobDescriptor.srvTextures[currentPipelineSrvIndex];

        // continue if this is a null resource.
        if (job->fragmentJobDescriptor.srvTextures[currentPipelineSrvIndex].resource.internalIndex == 0)
            continue;

        addBarrier(backendContext, vkCommandBuffer, &textureSRV.resource, FFX_RESOURCE_STATE_PIXEL_READ);

        const FfxResourceBinding binding = job->fragmentJobDescriptor.pipeline.srvTextureBindings[currentPipelineSrvIndex];

        // where to bind it
        const uint32_t currentSrvResourceIndex = job->fragmentJobDescriptor.pipeline.srvTextureBindings[currentPipelineSrvIndex].slotIndex;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writeDescriptorSets[descriptorWriteIndex].pImageInfo      = &imageDescriptorInfos[imageDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = binding.slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = binding.arrayIndex;

        const uint32_t resourceIndex = textureSRV.resource.internalIndex;
        const uint32_t srvViewIndex  = backendContext->pResources[resourceIndex].srvViewIndex;

        imageDescriptorInfos[imageDescriptorIndex]             = {};
        imageDescriptorInfos[imageDescriptorIndex].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        imageDescriptorInfos[imageDescriptorIndex].imageView   = backendContext->pResourceViews[srvViewIndex].imageView;

        imageDescriptorIndex++;
        descriptorWriteIndex++;
    }

    // bind buffer SRVs
    for (uint32_t currentPipelineSrvIndex = 0; currentPipelineSrvIndex < job->fragmentJobDescriptor.pipeline.srvBufferCount; ++currentPipelineSrvIndex)
    {
        FfxBufferSRV& bufferSRV = job->fragmentJobDescriptor.srvBuffers[currentPipelineSrvIndex];

        // continue if this is a null resource.
        if (job->fragmentJobDescriptor.srvBuffers[currentPipelineSrvIndex].resource.internalIndex == 0)
            continue;

        addBarrier(backendContext, vkCommandBuffer, &bufferSRV.resource, FFX_RESOURCE_STATE_PIXEL_READ);

        const FfxResourceBinding binding = job->fragmentJobDescriptor.pipeline.srvBufferBindings[currentPipelineSrvIndex];

        // source: SRV of buffer to bind
        const uint32_t resourceIndex = bufferSRV.resource.internalIndex;

        // where to bind it
        const uint32_t currentSrvResourceIndex = job->fragmentJobDescriptor.pipeline.srvBufferBindings[currentPipelineSrvIndex].slotIndex;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writeDescriptorSets[descriptorWriteIndex].pBufferInfo     = &bufferDescriptorInfos[bufferDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = binding.slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = binding.arrayIndex;

        bufferDescriptorInfos[bufferDescriptorIndex] = {};

        const auto& backendResource = backendContext->pResources[resourceIndex];
        const bool  isTensor        = (backendResource.resourceDescription.type == FFX_RESOURCE_TYPE_TENSOR);
        const bool  isBufferAliased = ((backendResource.resourceDescription.flags & FFX_RESOURCE_FLAGS_BUFFER_ALIASED) == FFX_RESOURCE_FLAGS_BUFFER_ALIASED);

        if (isBufferAliased)
        {
            bufferDescriptorInfos[bufferDescriptorIndex].buffer =
                isTensor ? backendResource.aliasedTensorBufferResource : backendResource.aliasedBufferResource;
            bufferDescriptorInfos[bufferDescriptorIndex].range = VK_WHOLE_SIZE;
        }
        else
        {
            bufferDescriptorInfos[bufferDescriptorIndex].buffer = backendResource.bufferResource;
            bufferDescriptorInfos[bufferDescriptorIndex].range  = bufferSRV.size > 0 ? bufferSRV.size : backendResource.resourceDescription.size;
        }
        bufferDescriptorInfos[bufferDescriptorIndex].offset = bufferSRV.offset;

        bufferDescriptorIndex++;
        descriptorWriteIndex++;
    }

    // bind tensor UAVs
    for (uint32_t currentPipelineUavIndex = 0; currentPipelineUavIndex < job->fragmentJobDescriptor.pipeline.uavTensorCount; ++currentPipelineUavIndex)
    {
        FfxTensor& tensor = job->fragmentJobDescriptor.uavTensors[currentPipelineUavIndex];

        if (tensor.resource.internalIndex == 0)
            continue;

        addBarrier(backendContext, vkCommandBuffer, &tensor.resource, FFX_RESOURCE_STATE_PIXEL_UAV);

        const FfxResourceBinding binding = job->fragmentJobDescriptor.pipeline.uavTensorBindings[currentPipelineUavIndex];

        const uint32_t resourceIndex   = job->fragmentJobDescriptor.uavTensors[currentPipelineUavIndex].resource.internalIndex;
        const uint32_t tensorViewIndex = backendContext->pResources[resourceIndex].tensorViewIndex;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].pNext           = &tensorDescriptorInfos[tensorDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_TENSOR_ARM;
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = binding.slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = binding.arrayIndex;

        tensorDescriptorInfos[tensorDescriptorIndex].tensorViewCount = 1;
        tensorDescriptorInfos[tensorDescriptorIndex].pTensorViews    = &backendContext->pResourceViews[tensorViewIndex].tensorView;

        tensorDescriptorIndex++;
        descriptorWriteIndex++;
    }

    // bind tensor SRVs
    for (uint32_t currentPipelineSrvIndex = 0; currentPipelineSrvIndex < job->fragmentJobDescriptor.pipeline.srvTensorCount; ++currentPipelineSrvIndex)
    {
        FfxTensor& tensor = job->fragmentJobDescriptor.srvTensors[currentPipelineSrvIndex];

        if (tensor.resource.internalIndex == 0)
            continue;

        addBarrier(backendContext, vkCommandBuffer, &tensor.resource, FFX_RESOURCE_STATE_PIXEL_READ);

        const FfxResourceBinding binding = job->fragmentJobDescriptor.pipeline.srvTensorBindings[currentPipelineSrvIndex];

        const uint32_t resourceIndex   = job->fragmentJobDescriptor.srvTensors[currentPipelineSrvIndex].resource.internalIndex;
        const uint32_t tensorViewIndex = backendContext->pResources[resourceIndex].tensorViewIndex;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].pNext           = &tensorDescriptorInfos[tensorDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_TENSOR_ARM;
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = binding.slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = binding.arrayIndex;

        tensorDescriptorInfos[tensorDescriptorIndex].tensorViewCount = 1;
        tensorDescriptorInfos[tensorDescriptorIndex].pTensorViews    = &backendContext->pResourceViews[tensorViewIndex].tensorView;

        tensorDescriptorIndex++;
        descriptorWriteIndex++;
    }

    // update uniform buffers
    for (uint32_t currentRootConstantIndex = 0; currentRootConstantIndex < job->fragmentJobDescriptor.pipeline.constCount; ++currentRootConstantIndex)
    {
        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writeDescriptorSets[descriptorWriteIndex].pBufferInfo     = &bufferDescriptorInfos[bufferDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding = job->fragmentJobDescriptor.pipeline.constantBufferBindings[currentRootConstantIndex].slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = 0;

        bufferDescriptorInfos[bufferDescriptorIndex] = constantBufferInfos[currentRootConstantIndex];

        bufferDescriptorIndex++;
        descriptorWriteIndex++;
    }

    // Transition RTs
    for (FfxUInt32 rt = 0; rt < job->fragmentJobDescriptor.pipeline.rtCount; ++rt)
    {
        addBarrier(backendContext, vkCommandBuffer, &job->fragmentJobDescriptor.rtTextures[rt].resource, FFX_RESOURCE_STATE_RENDER_TARGET);
    }

    // insert all the barriers
    flushBarriers(backendContext, vkCommandBuffer);

    // update all uavs and srvs
    VulkanWrapper().vkUpdateDescriptorSets(backendContext->device, descriptorWriteIndex, writeDescriptorSets, 0, nullptr);

    if (const FfxErrorCode errorCode = getOrCreateRenderPass(backendContext, job); errorCode != FFX_OK)
    {
        return ffxLogError(errorCode, "failed to prepare the render pass");
    }

    if (const FfxErrorCode errorCode = getOrCreateFrameBuffer(backendContext, job); errorCode != FFX_OK)
    {
        return ffxLogError(errorCode, "failed to prepare the framebuffer");
    }

    if (const FfxErrorCode errorCode = getOrCreateGraphicsPipeline(backendContext, job, callback); errorCode != FFX_OK)
    {
        return ffxLogError(errorCode, "failed to prepare the graphics pipeline");
    }

    constexpr VkClearValue clearColors[FFX_MAX_NUM_RTS] = {};
    const VkExtent2D       extent                       = {job->fragmentJobDescriptor.viewport[0], job->fragmentJobDescriptor.viewport[1]};

    VkRenderPassBeginInfo renderPassBeginInfo = {};
    renderPassBeginInfo.sType                 = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    renderPassBeginInfo.renderPass            = pipelineLayout->renderPass[pipelineLayout->renderPassIndex].handle;
    renderPassBeginInfo.framebuffer           = pipelineLayout->frameBuffer[pipelineLayout->frameBufferIndex].handle;
    renderPassBeginInfo.renderArea.offset.x   = 0;
    renderPassBeginInfo.renderArea.offset.y   = 0;
    renderPassBeginInfo.renderArea.extent     = extent;
    renderPassBeginInfo.clearValueCount       = job->fragmentJobDescriptor.pipeline.rtCount;
    renderPassBeginInfo.pClearValues          = (job->fragmentJobDescriptor.pipeline.rtCount > 0) ? clearColors : nullptr;

    VulkanWrapper().vkCmdBeginRenderPass(vkCommandBuffer, &renderPassBeginInfo, VK_SUBPASS_CONTENTS_INLINE);
    // bind pipeline
    VulkanWrapper().vkCmdBindPipeline(
        vkCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(job->fragmentJobDescriptor.pipeline.pipeline));

    // bind descriptor sets
    VulkanWrapper().vkCmdBindDescriptorSets(vkCommandBuffer,
                                            VK_PIPELINE_BIND_POINT_GRAPHICS,
                                            pipelineLayout->pipelineLayout,
                                            0,
                                            1,
                                            &pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex],
                                            0,
                                            nullptr);

    const VkViewport viewport = {0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height)};
    VulkanWrapper().vkCmdSetViewport(vkCommandBuffer, 0, 1, &viewport);

    const VkRect2D scissor = {{0, 0}, extent};
    VulkanWrapper().vkCmdSetScissor(vkCommandBuffer, 0, 1, &scissor);

    VulkanWrapper().vkCmdDraw(vkCommandBuffer, 3, 1, 0, 0);

    VulkanWrapper().vkCmdEndRenderPass(vkCommandBuffer);

    // move to another descriptor set for the next compute render job so that we don't overwrite descriptors in-use
    ++pipelineLayout->descriptorSetIndex;
    if (pipelineLayout->descriptorSetIndex >= (FFX_MAX_QUEUED_FRAMES * MAX_PIPELINE_USAGE_PER_FRAME))
        pipelineLayout->descriptorSetIndex = 0;

    return FFX_OK;
}

static FfxErrorCode executeGpuJobDataGraph(BackendContext_VK* backendContext, FfxGpuJobDescription* job, VkCommandBuffer vkCommandBuffer)
{
    BackendContext_VK::PipelineLayout* pipelineLayout =
        reinterpret_cast<BackendContext_VK::PipelineLayout*>(job->dataGraphJobDescription.pipeline.rootSignature);
    FFX_ASSERT(pipelineLayout->effectContextId < backendContext->maxEffectContexts);

    const BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[pipelineLayout->effectContextId];

    uint32_t             descriptorWriteIndex = 0;
    VkWriteDescriptorSet writeDescriptorSets[FFX_MAX_RESOURCE_COUNT];

    uint32_t                      tensorDescriptorIndex = 0;
    VkWriteDescriptorSetTensorARM tensorDescriptorInfos[FFX_MAX_RESOURCE_COUNT];
    for (int i = 0; i < FFX_MAX_RESOURCE_COUNT; ++i)
        tensorDescriptorInfos[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_TENSOR_ARM, nullptr};

    // These MUST be initialized
    uint32_t              imageDescriptorIndex = 0;
    VkDescriptorImageInfo imageDescriptorInfos[FFX_MAX_RESOURCE_COUNT];
    for (int i = 0; i < FFX_MAX_RESOURCE_COUNT; ++i)
        imageDescriptorInfos[i] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};

    // The data graph pipeline only bind the tensor resources and potentially texture resoruces for data graph optical flow
    FFX_ASSERT(job->dataGraphJobDescription.pipeline.srvBufferCount == 0);
    FFX_ASSERT(job->dataGraphJobDescription.pipeline.uavBufferCount == 0);
    FFX_ASSERT(job->dataGraphJobDescription.pipeline.staticTextureSrvCount == 0);
    FFX_ASSERT(job->dataGraphJobDescription.pipeline.staticBufferSrvCount == 0);
    FFX_ASSERT(job->dataGraphJobDescription.pipeline.staticTextureUavCount == 0);
    FFX_ASSERT(job->dataGraphJobDescription.pipeline.staticBufferUavCount == 0);
    FFX_ASSERT(job->dataGraphJobDescription.pipeline.rtCount == 0);

    // bind texture UAVs
    for (uint32_t currentPipelineUavIndex = 0; currentPipelineUavIndex < job->dataGraphJobDescription.pipeline.uavTextureCount; ++currentPipelineUavIndex)
    {
        FfxTextureUAV& textureUAV = job->dataGraphJobDescription.uavTextures[currentPipelineUavIndex];

        // continue if this is a null resource.
        if (job->dataGraphJobDescription.uavTextures[currentPipelineUavIndex].resource.internalIndex == 0)
            continue;

        BackendContext_VK::Resource& ffxResource  = backendContext->pResources[textureUAV.resource.internalIndex];
        const auto                   flags        = ffxResource.resourceDescription.flags;
        const bool                   imageAliased = (flags & FFX_RESOURCE_FLAGS_IMAGE_ALIASED) == FFX_RESOURCE_FLAGS_IMAGE_ALIASED;
        addBarrier(backendContext,
                   vkCommandBuffer,
                   &textureUAV.resource,
                   imageAliased ? FFX_RESOURCE_STATE_DATA_GRAPH_WRITE : FFX_RESOURCE_STATE_DATA_GRAPH_TEXTURE_WRITE);

        const FfxResourceBinding binding = job->dataGraphJobDescription.pipeline.uavTextureBindings[currentPipelineUavIndex];

        // where to bind it
        const uint32_t currentUavResourceIndex = job->dataGraphJobDescription.pipeline.uavTextureBindings[currentPipelineUavIndex].slotIndex;

        // source: UAV of resource to bind
        const uint32_t resourceIndex = textureUAV.resource.internalIndex;
        uint32_t       mipOffset     = textureUAV.mip;
        if (textureUAV.mip >= backendContext->pResources[resourceIndex].resourceDescription.mipCount)
            mipOffset = backendContext->pResources[resourceIndex].resourceDescription.mipCount - 1;
        const uint32_t uavViewIndex = backendContext->pResources[resourceIndex].uavViewIndex + mipOffset;

        writeDescriptorSets[descriptorWriteIndex]        = {};
        writeDescriptorSets[descriptorWriteIndex].sType  = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];

        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writeDescriptorSets[descriptorWriteIndex].pImageInfo      = &imageDescriptorInfos[imageDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = binding.slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = binding.arrayIndex;

        imageDescriptorInfos[imageDescriptorIndex]             = {};
        imageDescriptorInfos[imageDescriptorIndex].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        imageDescriptorInfos[imageDescriptorIndex].imageView   = backendContext->pResourceViews[uavViewIndex].imageView;

        imageDescriptorIndex++;
        descriptorWriteIndex++;
    }

    // bind texture SRVs
    for (uint32_t currentPipelineSrvIndex = 0; currentPipelineSrvIndex < job->dataGraphJobDescription.pipeline.srvTextureCount; ++currentPipelineSrvIndex)
    {
        FfxTextureSRV& textureSRV = job->dataGraphJobDescription.srvTextures[currentPipelineSrvIndex];

        // continue if this is a null resource.
        if (job->dataGraphJobDescription.srvTextures[currentPipelineSrvIndex].resource.internalIndex == 0)
            continue;

        BackendContext_VK::Resource& ffxResource  = backendContext->pResources[textureSRV.resource.internalIndex];
        const auto                   flags        = ffxResource.resourceDescription.flags;
        const bool                   imageAliased = (flags & FFX_RESOURCE_FLAGS_IMAGE_ALIASED) == FFX_RESOURCE_FLAGS_IMAGE_ALIASED;
        addBarrier(backendContext,
                   vkCommandBuffer,
                   &textureSRV.resource,
                   imageAliased ? FFX_RESOURCE_STATE_DATA_GRAPH_READ : FFX_RESOURCE_STATE_DATA_GRAPH_TEXTURE_READ);

        const FfxResourceBinding binding = job->dataGraphJobDescription.pipeline.srvTextureBindings[currentPipelineSrvIndex];

        // where to bind it
        const uint32_t currentSrvResourceIndex = job->dataGraphJobDescription.pipeline.srvTextureBindings[currentPipelineSrvIndex].slotIndex;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writeDescriptorSets[descriptorWriteIndex].pImageInfo      = &imageDescriptorInfos[imageDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = binding.slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = binding.arrayIndex;

        const uint32_t resourceIndex = textureSRV.resource.internalIndex;
        const uint32_t srvViewIndex  = backendContext->pResources[resourceIndex].srvViewIndex;

        imageDescriptorInfos[imageDescriptorIndex]             = {};
        imageDescriptorInfos[imageDescriptorIndex].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        imageDescriptorInfos[imageDescriptorIndex].imageView   = backendContext->pResourceViews[srvViewIndex].imageView;

        imageDescriptorIndex++;
        descriptorWriteIndex++;
    }

    // bind tensor UAVs
    for (uint32_t currentPipelineUavIndex = 0; currentPipelineUavIndex < job->dataGraphJobDescription.pipeline.uavTensorCount; ++currentPipelineUavIndex)
    {
        FfxTensor& tensor = job->dataGraphJobDescription.uavTensors[currentPipelineUavIndex];

        // continue if this is a null resource.
        if (tensor.resource.internalIndex == 0)
            continue;

        addBarrier(backendContext, vkCommandBuffer, &tensor.resource, FFX_RESOURCE_STATE_DATA_GRAPH_WRITE);

        const FfxResourceBinding binding = job->dataGraphJobDescription.pipeline.uavTensorBindings[currentPipelineUavIndex];

        const uint32_t resourceIndex   = job->dataGraphJobDescription.uavTensors[currentPipelineUavIndex].resource.internalIndex;
        const uint32_t tensorViewIndex = backendContext->pResources[resourceIndex].tensorViewIndex;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].pNext           = &tensorDescriptorInfos[tensorDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_TENSOR_ARM;
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = binding.slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = binding.arrayIndex;

        tensorDescriptorInfos[tensorDescriptorIndex].tensorViewCount = 1;
        tensorDescriptorInfos[tensorDescriptorIndex].pTensorViews    = &backendContext->pResourceViews[tensorViewIndex].tensorView;

        tensorDescriptorIndex++;
        descriptorWriteIndex++;
    }

    // bind tensor SRVs
    for (uint32_t currentPipelineSrvIndex = 0; currentPipelineSrvIndex < job->dataGraphJobDescription.pipeline.srvTensorCount; ++currentPipelineSrvIndex)
    {
        FfxTensor& tensor = job->dataGraphJobDescription.srvTensors[currentPipelineSrvIndex];

        // continue if this is a null resource.
        if (tensor.resource.internalIndex == 0)
            continue;

        addBarrier(backendContext, vkCommandBuffer, &tensor.resource, FFX_RESOURCE_STATE_DATA_GRAPH_READ);

        const FfxResourceBinding binding = job->dataGraphJobDescription.pipeline.srvTensorBindings[currentPipelineSrvIndex];

        const uint32_t resourceIndex   = job->dataGraphJobDescription.srvTensors[currentPipelineSrvIndex].resource.internalIndex;
        const uint32_t tensorViewIndex = backendContext->pResources[resourceIndex].tensorViewIndex;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].pNext           = &tensorDescriptorInfos[tensorDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_TENSOR_ARM;
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = binding.slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = binding.arrayIndex;

        tensorDescriptorInfos[tensorDescriptorIndex].tensorViewCount = 1;
        tensorDescriptorInfos[tensorDescriptorIndex].pTensorViews    = &backendContext->pResourceViews[tensorViewIndex].tensorView;

        tensorDescriptorIndex++;
        descriptorWriteIndex++;
    }

    // insert all the barriers
    flushBarriers(backendContext, vkCommandBuffer);

    // update all uavs and srvs
    VulkanWrapper().vkUpdateDescriptorSets(backendContext->device, descriptorWriteIndex, writeDescriptorSets, 0, nullptr);

    // bind pipeline
    VulkanWrapper().vkCmdBindPipeline(
        vkCommandBuffer, VK_PIPELINE_BIND_POINT_DATA_GRAPH_ARM, reinterpret_cast<VkPipeline>(job->dataGraphJobDescription.pipeline.pipeline));

    // bind descriptor sets
    VulkanWrapper().vkCmdBindDescriptorSets(vkCommandBuffer,
                                            VK_PIPELINE_BIND_POINT_DATA_GRAPH_ARM,
                                            pipelineLayout->pipelineLayout,
                                            0,
                                            1,
                                            &pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex],
                                            0,
                                            nullptr);

    VkDataGraphPipelineDispatchInfoARM dispatch_info = {};
    dispatch_info.sType                              = VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_DISPATCH_INFO_ARM;
    dispatch_info.flags                              = 0;

    if (effectContext.effectId == ARM_EFFECT_OPTICALFLOW)
    {
        VkDataGraphPipelineOpticalFlowDispatchInfoARM dispatch_optical_flow_info = {};
        dispatch_optical_flow_info.sType                                         = VK_STRUCTURE_TYPE_DATA_GRAPH_PIPELINE_OPTICAL_FLOW_DISPATCH_INFO_ARM;
        dispatch_optical_flow_info.pNext                                         = nullptr;
        dispatch_optical_flow_info.flags              = ffxGetVkOpticalFlowExecuteFlags(job->dataGraphJobDescription.opticalFlowExecuteFlags);
        dispatch_optical_flow_info.meanFlowL1NormHint = job->dataGraphJobDescription.meanFlowL1NormHint;
        dispatch_info.pNext                           = &dispatch_optical_flow_info;

        VulkanWrapper().vkCmdDispatchDataGraphARM(
            vkCommandBuffer, reinterpret_cast<VkDataGraphPipelineSessionARM>(job->dataGraphJobDescription.pipeline.session), &dispatch_info);
    }
    else
    {
        VulkanWrapper().vkCmdDispatchDataGraphARM(
            vkCommandBuffer, reinterpret_cast<VkDataGraphPipelineSessionARM>(job->dataGraphJobDescription.pipeline.session), &dispatch_info);
    }

    // move to another descriptor set for the next compute render job so that we don't overwrite descriptors in-use
    ++pipelineLayout->descriptorSetIndex;
    if (pipelineLayout->descriptorSetIndex >= (FFX_MAX_QUEUED_FRAMES * MAX_PIPELINE_USAGE_PER_FRAME))
        pipelineLayout->descriptorSetIndex = 0;

    return FFX_OK;
}

struct FfxGpuJobCopyParametersVK
{
    bool                       bufferToBuffer;
    bool                       bufferToImage;
    FfxBufferImageCopyRegionVK bufferImageRegion;
    VkImageCopy                imageCopies[FFX_MAX_IMAGE_COPY_MIPS];
    uint32_t                   numMipsToCopy;
};

static FfxErrorCode prepareGpuJobCopyVK(BackendContext_VK* backendContext, FfxGpuJobDescription* job, FfxGpuJobCopyParametersVK& copyParameters)
{
    const BackendContext_VK::Resource& ffxResourceSrc = backendContext->pResources[job->copyJobDescriptor.src.internalIndex];
    const BackendContext_VK::Resource& ffxResourceDst = backendContext->pResources[job->copyJobDescriptor.dst.internalIndex];

    copyParameters.bufferToBuffer =
        ffxResourceSrc.resourceDescription.type == FFX_RESOURCE_TYPE_BUFFER && ffxResourceDst.resourceDescription.type == FFX_RESOURCE_TYPE_BUFFER;
    copyParameters.bufferToImage =
        ffxResourceSrc.resourceDescription.type == FFX_RESOURCE_TYPE_BUFFER && ffxResourceDst.resourceDescription.type != FFX_RESOURCE_TYPE_BUFFER;

    if (copyParameters.bufferToImage)
    {
        const FfxErrorCode regionError = ffxGetBufferImageCopyRegionVK(
            ffxResourceSrc.resourceDescription, ffxResourceDst.resourceDescription, job->copyJobDescriptor.srcOffset, copyParameters.bufferImageRegion);
        if (regionError != FFX_OK)
            return regionError;
    }
    else if (!copyParameters.bufferToBuffer)
    {
        copyParameters.numMipsToCopy = FFX_MINIMUM(ffxResourceSrc.resourceDescription.mipCount, ffxResourceDst.resourceDescription.mipCount);
        if (copyParameters.numMipsToCopy == 0)
            return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "image copy requires at least one mip level");
        if (copyParameters.numMipsToCopy > FFX_MAX_IMAGE_COPY_MIPS)
            return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "image copy mip count exceeds FFX_MAX_IMAGE_COPY_MIPS");

        for (uint32_t mip = 0; mip < copyParameters.numMipsToCopy; ++mip)
        {
            FfxImageCopyRegionVK region{};
            const FfxErrorCode   regionError =
                ffxGetImageCopyRegionVK(ffxResourceSrc.resourceDescription, ffxResourceDst.resourceDescription, mip, job->copyJobDescriptor.copyMode, region);
            if (regionError != FFX_OK)
                return regionError;

            VkImageCopy& copyRegion              = copyParameters.imageCopies[mip];
            copyRegion                           = {};
            copyRegion.srcSubresource.aspectMask = getImageViewAspect(ffxResourceSrc.resourceDescription.usage);
            copyRegion.srcSubresource.layerCount = region.srcLayerCount;
            copyRegion.srcSubresource.mipLevel   = mip;
            copyRegion.dstSubresource.aspectMask = getImageViewAspect(ffxResourceDst.resourceDescription.usage);
            copyRegion.dstSubresource.layerCount = region.dstLayerCount;
            copyRegion.dstSubresource.mipLevel   = mip;
            copyRegion.extent                    = region.extent;
        }
    }

    return FFX_OK;
}

static FfxErrorCode executeGpuJobCopy(BackendContext_VK* backendContext, FfxGpuJobDescription* job, VkCommandBuffer vkCommandBuffer)
{
    FfxGpuJobCopyParametersVK copyParameters{};
    const FfxErrorCode        errorCode = prepareGpuJobCopyVK(backendContext, job, copyParameters);
    if (errorCode != FFX_OK)
        return errorCode;

    BackendContext_VK::Resource ffxResourceSrc = backendContext->pResources[job->copyJobDescriptor.src.internalIndex];
    BackendContext_VK::Resource ffxResourceDst = backendContext->pResources[job->copyJobDescriptor.dst.internalIndex];

    addBarrier(backendContext, vkCommandBuffer, &job->copyJobDescriptor.src, FFX_RESOURCE_STATE_COPY_SRC);
    addBarrier(backendContext, vkCommandBuffer, &job->copyJobDescriptor.dst, FFX_RESOURCE_STATE_COPY_DEST);
    flushBarriers(backendContext, vkCommandBuffer);

    if (copyParameters.bufferToBuffer)
    {
        VkBuffer vkResourceSrc = ffxResourceSrc.bufferResource;
        VkBuffer vkResourceDst = ffxResourceDst.bufferResource;

        VkBufferCopy bufferCopy = {};

        bufferCopy.dstOffset = job->copyJobDescriptor.dstOffset;
        bufferCopy.srcOffset = job->copyJobDescriptor.srcOffset;
        bufferCopy.size      = job->copyJobDescriptor.size > 0 ? job->copyJobDescriptor.size : ffxResourceSrc.resourceDescription.width;

        VulkanWrapper().vkCmdCopyBuffer(vkCommandBuffer, vkResourceSrc, vkResourceDst, 1, &bufferCopy);
    }
    else if (copyParameters.bufferToImage)
    {
        VkBuffer vkResourceSrc = ffxResourceSrc.bufferResource;
        VkImage  vkResourceDst = ffxResourceDst.imageResource;

        VkImageSubresourceLayers subresourceLayers = {};

        subresourceLayers.aspectMask     = getImageViewAspect(ffxResourceDst.resourceDescription.usage);
        subresourceLayers.baseArrayLayer = 0;
        subresourceLayers.layerCount     = copyParameters.bufferImageRegion.layerCount;
        subresourceLayers.mipLevel       = 0;

        VkOffset3D offset = {};

        offset.x = 0;
        offset.y = 0;
        offset.z = 0;

        VkBufferImageCopy bufferImageCopy = {};

        bufferImageCopy.bufferOffset      = static_cast<VkDeviceSize>(job->copyJobDescriptor.srcOffset);
        bufferImageCopy.bufferRowLength   = 0;
        bufferImageCopy.bufferImageHeight = 0;
        bufferImageCopy.imageSubresource  = subresourceLayers;
        bufferImageCopy.imageOffset       = offset;
        bufferImageCopy.imageExtent       = copyParameters.bufferImageRegion.extent;

        VulkanWrapper().vkCmdCopyBufferToImage(vkCommandBuffer, vkResourceSrc, vkResourceDst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bufferImageCopy);
    }
    else
    {
        VkImage vkResourceSrc = ffxResourceSrc.imageResource;
        VkImage vkResourceDst = ffxResourceDst.imageResource;

        VulkanWrapper().vkCmdCopyImage(vkCommandBuffer,
                                       vkResourceSrc,
                                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       vkResourceDst,
                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                       copyParameters.numMipsToCopy,
                                       copyParameters.imageCopies);
    }

    return FFX_OK;
}

static FfxErrorCode executeGpuJobBarrier(BackendContext_VK* backendContext, FfxGpuJobDescription* job, VkCommandBuffer vkCommandBuffer)
{
    addBarrier(backendContext, vkCommandBuffer, &job->barrierDescriptor.resource, job->barrierDescriptor.newState);
    flushBarriers(backendContext, vkCommandBuffer);

    return FFX_OK;
}

static FfxErrorCode executeGpuJobTimestamp(BackendContext_VK* backendContext, FfxGpuJobDescription* job, VkCommandBuffer vkCommandBuffer)
{
    return FFX_OK;
}

static FfxErrorCode executeGpuJobClearFloat(BackendContext_VK* backendContext, FfxGpuJobDescription* job, VkCommandBuffer vkCommandBuffer)
{
    uint32_t idx = job->clearJobDescriptor.target.internalIndex;

    BackendContext_VK::Resource ffxResource = backendContext->pResources[idx];

    if (ffxResource.resourceDescription.type == FFX_RESOURCE_TYPE_BUFFER)
    {
        addBarrier(backendContext, vkCommandBuffer, &job->clearJobDescriptor.target, FFX_RESOURCE_STATE_COPY_DEST);
        flushBarriers(backendContext, vkCommandBuffer);

        VkBuffer vkResource = ffxResource.bufferResource;

        VulkanWrapper().vkCmdFillBuffer(vkCommandBuffer, vkResource, 0, VK_WHOLE_SIZE, (uint32_t)job->clearJobDescriptor.color[0]);
    }
    else if (ffxResource.resourceDescription.type == FFX_RESOURCE_TYPE_TENSOR &&
             (ffxResource.resourceDescription.flags & FFX_RESOURCE_FLAGS_IMAGE_ALIASED) != FFX_RESOURCE_FLAGS_IMAGE_ALIASED)
    {
        // no vk function for clearing a tensor - must use a shader, which is not an effect agnostic job.
    }
    else
    {
        VkImage vkResource = ffxResource.imageResource;

        const bool isDepthTarget   = FFX_CONTAINS_FLAG(ffxResource.resourceDescription.usage, FFX_RESOURCE_USAGE_DEPTHTARGET);
        const bool isStencilTarget = FFX_CONTAINS_FLAG(ffxResource.resourceDescription.usage, FFX_RESOURCE_USAGE_STENCILTARGET);
        const bool isD32DepthOnly  = isDepthTarget && !isStencilTarget && ffxResource.resourceDescription.format == FFX_SURFACE_FORMAT_R32_FLOAT;

        if ((isDepthTarget || isStencilTarget) && !isD32DepthOnly)
        {
            return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "float clear only supports depth-only D32_SFLOAT images");
        }

        addBarrier(backendContext, vkCommandBuffer, &job->clearJobDescriptor.target, FFX_RESOURCE_STATE_COPY_DEST);
        flushBarriers(backendContext, vkCommandBuffer);

        if (isD32DepthOnly)
        {
            VkClearDepthStencilValue clearDepthStencilValue{};
            clearDepthStencilValue.depth = job->clearJobDescriptor.color[0];

            VkImageSubresourceRange range{};
            range.aspectMask     = VK_IMAGE_ASPECT_DEPTH_BIT;
            range.baseMipLevel   = 0;
            range.levelCount     = ffxResource.resourceDescription.mipCount;
            range.baseArrayLayer = 0;
            range.layerCount     = VK_REMAINING_ARRAY_LAYERS;

            VulkanWrapper().vkCmdClearDepthStencilImage(vkCommandBuffer, vkResource, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearDepthStencilValue, 1, &range);
            return FFX_OK;
        }

        VkClearColorValue clearColorValue = {};

        clearColorValue.float32[0] = job->clearJobDescriptor.color[0];
        clearColorValue.float32[1] = job->clearJobDescriptor.color[1];
        clearColorValue.float32[2] = job->clearJobDescriptor.color[2];
        clearColorValue.float32[3] = job->clearJobDescriptor.color[3];

        VkImageSubresourceRange range;
        range.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        range.baseMipLevel   = 0;
        range.levelCount     = ffxResource.resourceDescription.mipCount;
        range.baseArrayLayer = 0;
        range.layerCount     = VK_REMAINING_ARRAY_LAYERS;

        // For aliased tensors, we need to clear as SINT
        if (ffxResource.resourceDescription.type == FFX_RESOURCE_TYPE_TENSOR)
        {
            vkResource                            = ffxResource.aliasedTensorImageResource;
            VkClearColorValue clearColorValueSint = {};
            clearColorValueSint.int32[0]          = static_cast<int32_t>(job->clearJobDescriptor.color[0] * 255 - 128);
            clearColorValueSint.int32[1]          = static_cast<int32_t>(job->clearJobDescriptor.color[1] * 255 - 128);
            clearColorValueSint.int32[2]          = static_cast<int32_t>(job->clearJobDescriptor.color[2] * 255 - 128);
            clearColorValueSint.int32[3]          = static_cast<int32_t>(job->clearJobDescriptor.color[3] * 255 - 128);
            clearColorValue                       = clearColorValueSint;
        }
        VulkanWrapper().vkCmdClearColorImage(vkCommandBuffer, vkResource, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearColorValue, 1, &range);
    }

    return FFX_OK;
}

static FfxErrorCode executeGpuJobClearUint(BackendContext_VK* backendContext, FfxGpuJobDescription* job, VkCommandBuffer vkCommandBuffer)
{
    uint32_t idx = job->clearUintJobDescriptor.target.internalIndex;

    BackendContext_VK::Resource ffxResource = backendContext->pResources[idx];

    if (ffxResource.resourceDescription.type == FFX_RESOURCE_TYPE_BUFFER)
    {
        addBarrier(backendContext, vkCommandBuffer, &job->clearUintJobDescriptor.target, FFX_RESOURCE_STATE_COPY_DEST);
        flushBarriers(backendContext, vkCommandBuffer);

        VkBuffer vkResource = ffxResource.bufferResource;

        VulkanWrapper().vkCmdFillBuffer(vkCommandBuffer, vkResource, 0, VK_WHOLE_SIZE, job->clearUintJobDescriptor.color[0]);
    }
    else if (ffxResource.resourceDescription.type == FFX_RESOURCE_TYPE_TENSOR &&
             (ffxResource.resourceDescription.flags & FFX_RESOURCE_FLAGS_IMAGE_ALIASED) != FFX_RESOURCE_FLAGS_IMAGE_ALIASED)
    {
        // no vk function for clearing a tensor - must use a shader, which is not an effect agnostic job.
    }
    else
    {
        addBarrier(backendContext, vkCommandBuffer, &job->clearUintJobDescriptor.target, FFX_RESOURCE_STATE_COPY_DEST);
        flushBarriers(backendContext, vkCommandBuffer);

        VkImage vkResource = ffxResource.imageResource;

        VkClearColorValue clearColorValue = {};

        clearColorValue.uint32[0] = job->clearUintJobDescriptor.color[0];
        clearColorValue.uint32[1] = job->clearUintJobDescriptor.color[1];
        clearColorValue.uint32[2] = job->clearUintJobDescriptor.color[2];
        clearColorValue.uint32[3] = job->clearUintJobDescriptor.color[3];

        VkImageSubresourceRange range;
        range.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        range.baseMipLevel   = 0;
        range.levelCount     = ffxResource.resourceDescription.mipCount;
        range.baseArrayLayer = 0;
        range.layerCount     = VK_REMAINING_ARRAY_LAYERS;
        VulkanWrapper().vkCmdClearColorImage(vkCommandBuffer, vkResource, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearColorValue, 1, &range);
    }

    return FFX_OK;
}

FfxErrorCode ExecuteGpuJobsVK(FfxInterface* backendInterface, FfxCommandList commandList, FfxUInt32 effectContextId)
{
    FFX_ASSERT(nullptr != backendInterface);
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    FFX_ASSERT(nullptr != commandList);
    VkCommandBuffer vkCommandBuffer = reinterpret_cast<VkCommandBuffer>(commandList);

    for (uint32_t i = 0; i < backendContext->gpuJobCount; ++i)
    {
        FfxGpuJobDescription* gpuJob = &backendContext->pGpuJobs[i];
        if (gpuJob->jobType == FFX_GPU_JOB_COPY)
        {
            FfxGpuJobCopyParametersVK copyParameters{};
            const FfxErrorCode        errorCode = prepareGpuJobCopyVK(backendContext, gpuJob, copyParameters);
            if (errorCode != FFX_OK)
            {
                backendContext->gpuJobCount = 0;
                return errorCode;
            }
        }
    }

    FfxErrorCode errorCode = FFX_OK;

    for (uint32_t i = 0; i < backendContext->gpuJobCount; ++i)
    {
        FfxGpuJobDescription* gpuJob = &backendContext->pGpuJobs[i];

        // If we have a label for the job, drop a marker for it
#ifdef FFX_DEBUG
        if (gpuJob->jobLabel[0])
        {
            beginMarkerVK(backendContext, vkCommandBuffer, gpuJob->jobLabel);
        }
#endif

        switch (gpuJob->jobType)
        {
        case FFX_GPU_JOB_CLEAR_FLOAT:
        {
            errorCode = executeGpuJobClearFloat(backendContext, gpuJob, vkCommandBuffer);
            break;
        }
        case FFX_GPU_JOB_COPY:
        {
            errorCode = executeGpuJobCopy(backendContext, gpuJob, vkCommandBuffer);
            break;
        }
        case FFX_GPU_JOB_COMPUTE:
        {
            errorCode = executeGpuJobCompute(backendContext, gpuJob, vkCommandBuffer, effectContextId);
            break;
        }
        case FFX_GPU_JOB_BARRIER:
        {
            errorCode = executeGpuJobBarrier(backendContext, gpuJob, vkCommandBuffer);
            break;
        }
        case FFX_GPU_JOB_FRAGMENT:
        {
            errorCode = executeGpuJobFragment(backendContext, gpuJob, vkCommandBuffer, backendInterface->fpMessage);
            break;
        }
        case FFX_GPU_JOB_DATA_GRAPH:
        {
            errorCode = executeGpuJobDataGraph(backendContext, gpuJob, vkCommandBuffer);
            break;
        }
        case FFX_GPU_JOB_CLEAR_UINT:
        {
            errorCode = executeGpuJobClearUint(backendContext, gpuJob, vkCommandBuffer);
            break;
        }
        default:;
        }

#ifdef FFX_DEBUG
        if (gpuJob->jobLabel[0])
        {
            endMarkerVK(backendContext, vkCommandBuffer);
        }
#endif
        if (errorCode != FFX_OK)
        {
            break;
        }
    }

    // Consume failed batches too so another execution call cannot replay their jobs.
    backendContext->gpuJobCount = 0;

    FFX_VALIDATE(errorCode);
    return FFX_OK;
}

void RegisterConstantBufferAllocatorVK(FfxInterface* backendInterface, FfxConstantBufferAllocator fpConstantAllocator)
{
    if (!backendInterface || !backendInterface->scratchBuffer)
    {
        return;
    }

    BackendContext_VK*          backendContext = reinterpret_cast<BackendContext_VK*>(backendInterface->scratchBuffer);
    std::lock_guard<std::mutex> cbLock{backendContext->uniformBufferMutex};
    backendContext->fpConstantAllocator = fpConstantAllocator;
}

FfxCommandQueue ffxGetCommandQueueVK(VkQueue commandQueue)
{
    FFX_ASSERT(commandQueue != VK_NULL_HANDLE);
    return reinterpret_cast<FfxCommandQueue>(commandQueue);
}

FfxSwapchain ffxGetSwapchainVK(VkSwapchainKHR swapchain)
{
    FFX_ASSERT(swapchain != VK_NULL_HANDLE);
    return reinterpret_cast<FfxSwapchain>(swapchain);
}

VkSwapchainKHR ffxGetVKSwapchain(FfxSwapchain ffxSwapchain)
{
    return reinterpret_cast<VkSwapchainKHR>(ffxSwapchain);
}
