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

#pragma once
#include <FidelityFX/host/ffx_types.h>
#include "ffx_logging.h"
#include <ffx_api/ffx_api.hpp>
#include <ffx_api/ffx_api_resource_convert.h>
#include <ffx_api/ffx_api_types.h>
#ifdef FFX_ENABLE_CPU_HEAP_TRACKING
#include <ffx_heap_tracker.hpp>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static constexpr uint32_t MSG_BUFFER_SIZE = 256;

/// Validates a boolean condition and returns an FfxApiReturnCodes code if the condition is not met.
///
/// Use this macro to validate parameters and invariants in ffx-api provider entry points.
///
/// @param [in] _cond    The condition expression to evaluate (e.g., ptr != nullptr).
/// @param [in] _retcode The API return code to return on failure (e.g., FFX_API_RETURN_ERROR_PARAMETER).
///                      Must be of type FfxApiReturnCodes or ffxReturnCode_t, not an internal FfxErrorCode.
#define VERIFY(_cond, _retcode)                                                                                                                       \
    do                                                                                                                                                \
    {                                                                                                                                                 \
        static_assert(                                                                                                                                \
            std::is_same_v<std::decay_t<decltype(_retcode)>, FfxApiReturnCodes> || std::is_same_v<std::decay_t<decltype(_retcode)>, ffxReturnCode_t>, \
            "VERIFY requires an FfxApiReturnCodes / ffxReturnCode_t value");                                                                          \
        if (!(_cond))                                                                                                                                 \
        {                                                                                                                                             \
            char ffxMsg[MSG_BUFFER_SIZE];                                                                                                             \
            snprintf(ffxMsg, sizeof(ffxMsg), "validation failed: %s (return code %u)", #_cond, static_cast<uint32_t>(_retcode));                      \
            ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, ffxMsg);                                                                     \
            return _retcode;                                                                                                                          \
        }                                                                                                                                             \
    } while (0)

/// Executes an expression returning an API return code (FfxApiReturnCodes / ffxReturnCode_t).
///
/// If the expression does not return FFX_API_RETURN_OK, logs the failure and propagates
/// the returned FfxApiReturnCodes error code to the caller.
///
/// @note Use TRY when invoking functions that return FfxApiReturnCodes / ffxReturnCode_t
///       (e.g., CreateBackend, MustCreateBackend, or other provider APIs).
///       Do NOT use TRY for internal SDK APIs returning FfxErrorCode; use TRY2 instead.
///
/// @param [in] _expr An expression returning FfxApiReturnCodes or ffxReturnCode_t.
#define TRY(_expr)                                                                                                                                        \
    do                                                                                                                                                    \
    {                                                                                                                                                     \
        static_assert(std::is_same_v<std::decay_t<decltype(_expr)>, FfxApiReturnCodes> || std::is_same_v<std::decay_t<decltype(_expr)>, ffxReturnCode_t>, \
                      "TRY requires an expression returning FfxApiReturnCodes / ffxReturnCode_t (use TRY2 for FfxErrorCode)");                            \
        const auto ffxReturnCode = (_expr);                                                                                                               \
        if (ffxReturnCode != FFX_API_RETURN_OK)                                                                                                           \
        {                                                                                                                                                 \
            char ffxMsg[MSG_BUFFER_SIZE];                                                                                                                 \
            snprintf(ffxMsg, sizeof(ffxMsg), "call failed: %s (FfxApiReturnCodes=%u)", #_expr, static_cast<uint32_t>(ffxReturnCode));                     \
            ffxLogMessage(ffxLogComponentName(), FFX_MESSAGE_TYPE_ERROR, ffxMsg);                                                                         \
            return ffxReturnCode;                                                                                                                         \
        }                                                                                                                                                 \
    } while (0)

/// Executes an expression returning an internal SDK error code (FfxErrorCode / FfxErrorCodes).
///
/// If the expression does not return FFX_OK, logs the internal SDK error code and reason,
/// and translates the failure into FFX_API_RETURN_ERROR_RUNTIME_ERROR for the ffx-api caller.
///
/// @note Use TRY2 when invoking internal FidelityFX SDK host or backend APIs
///       (e.g., ffxCreateContext, fpCreateResource, ffxGetInterfaceVK).
///       Do NOT use TRY2 for expressions returning FfxApiReturnCodes; use TRY instead.
///
/// @param [in] _expr An expression returning FfxErrorCode or FfxErrorCodes.
#define TRY2(_expr)                                                                                                                                \
    do                                                                                                                                             \
    {                                                                                                                                              \
        static_assert(std::is_same_v<std::decay_t<decltype(_expr)>, FfxErrorCode> || std::is_same_v<std::decay_t<decltype(_expr)>, FfxErrorCodes>, \
                      "TRY2 requires an expression returning FfxErrorCode or FfxErrorCodes");                                                      \
        const FfxErrorCode ffxErrorCode = (_expr);                                                                                                 \
        if (ffxErrorCode != FFX_OK)                                                                                                                \
        {                                                                                                                                          \
            ffxLogError(ffxErrorCode, "call failed: " #_expr);                                                                                     \
            return FFX_API_RETURN_ERROR_RUNTIME_ERROR;                                                                                             \
        }                                                                                                                                          \
    } while (0)

struct Allocator
{
    const ffxAllocationCallbacks* cb;
#ifdef FFX_ENABLE_CPU_HEAP_TRACKING
    ffx::EffectHeapTracker* heapTracker = nullptr;
#endif

    void* alloc(size_t sz)
    {
        void* allocation = nullptr;
        if (cb)
            allocation = cb->alloc(cb->pUserData, static_cast<uint64_t>(sz));
        else
            allocation = malloc(sz);
#ifdef FFX_ENABLE_CPU_HEAP_TRACKING
        if (allocation && heapTracker)
            heapTracker->Add(sz);
#endif
        return allocation;
    }

    void dealloc(void* ptr, size_t sz)
    {
#ifdef FFX_ENABLE_CPU_HEAP_TRACKING
        if (ptr && heapTracker)
            heapTracker->Remove(sz);
#endif
        if (cb)
            cb->dealloc(cb->pUserData, ptr);
        else
            free(ptr);
    }

#ifdef FFX_ENABLE_CPU_HEAP_TRACKING
    Allocator withTracker(ffx::EffectHeapTracker& tracker) const
    {
        return {cb, &tracker};
    }
#endif

    template <typename T>
    T* construct()
    {
        void* addr = alloc(sizeof(T));
        return reinterpret_cast<T*>(addr);
    }

    template <typename T, typename... Args>
    T* construct(Args&&... args)
    {
        void* addr = alloc(sizeof(T));
        return ::new (addr) T(std::forward<Args>(args)...);
    }
};

class ffxProvider
{
public:
    virtual ~ffxProvider() = default;

    virtual bool CanProvide(uint64_t) const
    {
        return false;
    }

    virtual uint64_t GetId() const = 0;

    virtual const char* GetVersionName() const = 0;

    virtual ffxReturnCode_t CreateContext(ffxContext* context, ffxCreateContextDescHeader* desc, Allocator& alloc) const = 0;

    virtual ffxReturnCode_t DestroyContext(ffxContext* context, Allocator& alloc) const = 0;

    virtual ffxReturnCode_t Configure(ffxContext* context, const ffxConfigureDescHeader* desc) const = 0;

    virtual ffxReturnCode_t Query(ffxContext* context, ffxQueryDescHeader* desc) const = 0;

    virtual ffxReturnCode_t Dispatch(ffxContext* context, const ffxDispatchDescHeader* desc) const = 0;
};

const ffxProvider* GetffxProvider(ffxStructType_t descType, uint64_t overrideId, void* device);

const ffxProvider* GetAssociatedProvider(ffxContext* context);

uint64_t GetProviderCount(ffxStructType_t descType, void* device);

uint64_t GetProviderVersions(ffxStructType_t descType, void* device, uint64_t capacity, uint64_t* versionIds, const char** versionNames);

struct InternalContextHeader
{
    const ffxProvider* provider;
};

static inline void ffxProviderLogMessage(ffxApiMessage callback, uint32_t type, const char* message)
{
    ffxLogMessage(ffxLogComponentName(), static_cast<FfxMsgType>(type), message);
    if (callback && message)
    {
        callback(type, message);
    }
}

template <typename T>
static inline T ConvertEnum(uint32_t enumVal)
{
    return static_cast<T>(enumVal);
}

static inline FfxResource Convert(const FfxApiResource& inRes)
{
    return ffxApiToResource(inRes);
}

static inline FfxApiResource Convert(const FfxResource& inRes)
{
    return ffxApiFromResource(inRes);
}

struct NeuralPrerequisiteEvalInput
{
    const char*                          effectName           = nullptr;
    const char*                          logComponent         = nullptr;
    const FfxPhysicalDeviceCapabilities* caps                 = nullptr;
    bool                                 fragmentViable       = false;
    bool                                 computeViable        = false;
    bool                                 requiresOpticalFlow  = false;
    bool                                 validOpticalFlowGrid = false;
};

/// Evaluates physical-device capabilities into a 3-state prerequisite result and logs detailed diagnostics.
inline FfxApiPrerequisiteResult EvaluateNeuralPrerequisites(const NeuralPrerequisiteEvalInput& input) noexcept
{
    const FfxPhysicalDeviceCapabilities& caps = *input.caps;
    char                                 msg[512]{};

    if (!caps.apiVersionSupported)
    {
        constexpr uint32_t reasons = static_cast<uint32_t>(FFX_API_PREREQUISITE_REASON_API_VERSION);
        snprintf(msg,
                 sizeof(msg),
                 "%s prerequisites unsupported (vendorId=0x%04x, reasons=0x%02x): physical device requires Vulkan 1.3+, instance requires Vulkan 1.1+, and "
                 "standard API variant",
                 input.effectName,
                 caps.vendorId,
                 reasons);
        ffxLogMessage(input.logComponent, FFX_MESSAGE_TYPE_WARNING, msg);
        return {static_cast<uint32_t>(FFX_API_PREREQUISITE_SUPPORT_UNSUPPORTED), reasons};
    }

    char   details[384]{};
    size_t detailsLen   = 0u;
    auto   appendDetail = [&details, &detailsLen](const char* item) noexcept {
        if (detailsLen >= sizeof(details) - 1u)
        {
            return;
        }
        const int written = snprintf(details + detailsLen, sizeof(details) - detailsLen, "%s%s", (detailsLen > 0u) ? "; " : "", item);
        if (written > 0)
        {
            const size_t added = static_cast<size_t>(written);
            detailsLen         = (detailsLen + added < sizeof(details)) ? (detailsLen + added) : (sizeof(details) - 1u);
        }
    };

    constexpr uint32_t kQualcommVendorId = 0x5143u;
    uint32_t           reasons           = 0u;
    if (caps.vendorId == kQualcommVendorId)
    {
        reasons |= static_cast<uint32_t>(FFX_API_PREREQUISITE_REASON_DEVICE_UNSUPPORTED);
        appendDetail("unsupported GPU vendor (0x5143)");
    }
    if (!caps.tensorSupported)
    {
        reasons |= static_cast<uint32_t>(FFX_API_PREREQUISITE_REASON_TENSOR);
        appendDetail("missing VK_ARM_tensors or tensors feature");
    }
    if (!caps.dataGraphSupported)
    {
        reasons |= static_cast<uint32_t>(FFX_API_PREREQUISITE_REASON_DATA_GRAPH);
        appendDetail("missing VK_ARM_data_graph or dataGraph/dataGraphShaderModule features");
    }
    if (input.requiresOpticalFlow)
    {
        if (!caps.dataGraphOFSupported)
        {
            reasons |= static_cast<uint32_t>(FFX_API_PREREQUISITE_REASON_OPTICAL_FLOW);
            appendDetail("missing VK_ARM_data_graph_optical_flow or dataGraphOpticalFlow feature");
        }
        else if (caps.dataGraphSupported && caps.dataGraphQueueSupported && !input.validOpticalFlowGrid)
        {
            reasons |= static_cast<uint32_t>(FFX_API_PREREQUISITE_REASON_OPTICAL_FLOW);
            appendDetail("no compatible optical-flow output grid or valid resolution limits");
        }
    }

    const bool viableShaderPath = input.fragmentViable || input.computeViable;
    if (!caps.extendedSynchronizationSupported || !caps.shaderInt16Supported || !caps.shaderInt8Supported || !caps.vulkanMemoryModelSupported ||
        !viableShaderPath)
    {
        reasons |= static_cast<uint32_t>(FFX_API_PREREQUISITE_REASON_SHADER_FEATURES);
        if (!caps.extendedSynchronizationSupported)
        {
            appendDetail("missing synchronization2");
        }
        if (!caps.shaderInt16Supported)
        {
            appendDetail("missing shaderInt16");
        }
        if (!caps.shaderInt8Supported)
        {
            appendDetail("missing shaderInt8");
        }
        if (!caps.vulkanMemoryModelSupported)
        {
            appendDetail("missing vulkanMemoryModel/vulkanMemoryModelDeviceScope");
        }
        if (!viableShaderPath)
        {
            appendDetail("no viable shader path (missing fragmentStoresAndAtomics or tensor/8-bit storage access)");
        }
    }

    if (caps.dataGraphSupported && !caps.dataGraphQueueSupported)
    {
        reasons |= static_cast<uint32_t>(FFX_API_PREREQUISITE_REASON_QUEUE_FAMILY);
        appendDetail("no single queue family supports graphics, compute, data-graph, and neural operations");
    }
    else if (input.requiresOpticalFlow && caps.dataGraphSupported && caps.dataGraphOFSupported && input.validOpticalFlowGrid && !caps.opticalFlowQueueSupported)
    {
        reasons |= static_cast<uint32_t>(FFX_API_PREREQUISITE_REASON_QUEUE_FAMILY);
        appendDetail("neural queue family does not support compatible optical-flow operations");
    }

    auto logAuxDataGraphDeps = [&]() noexcept {
        if (caps.dataGraphSupported && (!caps.shaderReplicatedCompositesSupported || !caps.deferredHostOperationsSupported))
        {
            char infoMsg[256]{};
            snprintf(infoMsg,
                     sizeof(infoMsg),
                     "%s prerequisite diagnostic (replicatedComposites=%u, deferredHostOps=%u)",
                     input.effectName,
                     caps.shaderReplicatedCompositesSupported ? 1u : 0u,
                     caps.deferredHostOperationsSupported ? 1u : 0u);
            ffxLogMessage(input.logComponent, FFX_MESSAGE_TYPE_INFO, infoMsg);
        }
    };

    if (reasons != 0u)
    {
        snprintf(msg, sizeof(msg), "%s prerequisites unsupported (vendorId=0x%04x, reasons=0x%02x): %s", input.effectName, caps.vendorId, reasons, details);
        ffxLogMessage(input.logComponent, FFX_MESSAGE_TYPE_WARNING, msg);
        logAuxDataGraphDeps();
        return {static_cast<uint32_t>(FFX_API_PREREQUISITE_SUPPORT_UNSUPPORTED), reasons};
    }

    if (!caps.fp16Supported)
    {
        appendDetail("FP16 unavailable (falls back to FP32)");
    }
    if (!input.fragmentViable && input.computeViable)
    {
        appendDetail("default fragment path unavailable (requires explicit compute stage flags)");
    }
    if (detailsLen > 0u)
    {
        constexpr uint32_t partialReasons = static_cast<uint32_t>(FFX_API_PREREQUISITE_REASON_SHADER_FEATURES);
        snprintf(msg,
                 sizeof(msg),
                 "%s prerequisites partially supported (vendorId=0x%04x, reasons=0x%02x): %s",
                 input.effectName,
                 caps.vendorId,
                 partialReasons,
                 details);
        ffxLogMessage(input.logComponent, FFX_MESSAGE_TYPE_WARNING, msg);
        logAuxDataGraphDeps();
        return {static_cast<uint32_t>(FFX_API_PREREQUISITE_SUPPORT_PARTIAL), partialReasons};
    }

    snprintf(msg,
             sizeof(msg),
             "%s prerequisites supported (vendorId=0x%04x, nativeFragmentTensor=%u, replicatedComposites=%u, deferredHostOps=%u)",
             input.effectName,
             caps.vendorId,
             caps.fragmentSupportTensor ? 1u : 0u,
             caps.shaderReplicatedCompositesSupported ? 1u : 0u,
             caps.deferredHostOperationsSupported ? 1u : 0u);
    ffxLogMessage(input.logComponent, FFX_MESSAGE_TYPE_INFO, msg);
    return {static_cast<uint32_t>(FFX_API_PREREQUISITE_SUPPORT_SUPPORTED), static_cast<uint32_t>(FFX_API_PREREQUISITE_REASON_NONE)};
}
