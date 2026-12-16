/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

// Prevent vulkan.h from declaring Vulkan API functions as prototypes;
// the layer itself exports them, so duplicates would cause redefinition errors.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif

#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include "LayerPropertyEnumeration.h"

#include <assert.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>

#include <cstdarg>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "NGLayerLogging.h"
#include "NGLayerSharedState.h"
#include "NGFiRuntime.h"

#if defined(_WIN32)
// NOMINMAX prevents windows.h from defining min/max as macros, which would
// break std::min / std::max usage later in this file.
#define NOMINMAX
#include <windows.h>
#endif

static std::mutex                   g_Lock;
typedef std::lock_guard<std::mutex> ScopedLock;

#if defined(__ANDROID__) || defined(_WIN32)
#define NGLAYER_USE_FRAME_INTERPOLATION 1
#else
#define NGLAYER_USE_FRAME_INTERPOLATION 0
#endif

#if NGLAYER_USE_FRAME_INTERPOLATION
#include <FidelityFX/host/backends/vk/ffx_vk.h>
#include <FidelityFX/host/backends/vk/vk_wrapper.h>
#include "NGLayerDirectOutput.h"
#include "NGLayerOptionalDispatch.h"

// Protected by g_Lock; fixed for the Layer lifetime once device creation starts.
static bool g_pacingEnabled             = false;
static bool g_pacingConfigurationLocked = false;
#endif

#if defined(__ANDROID__)
#include <android/log.h>
#include <android/native_window.h>
#include <dlfcn.h>
#include <unistd.h>
#include <vulkan/vulkan_android.h>
#include <time.h>  // clock_gettime(CLOCK_MONOTONIC)

static ANativeWindow* g_nativeWindow = nullptr;
#endif

// ---------------------------------------------------------------------------
// SDK-owned FI operations; legacy shared-state exports remain compatibility-only.
// ---------------------------------------------------------------------------
static const NGFiRuntimeApi* TryRuntime()
{
    static const auto* api = [] {
        const auto* runtime = NGFiGetRuntimeApi(NGFiRuntimeVersion, sizeof(NGFiRuntimeApi));
        if (!runtime)
            NGLayerLog(NGLayerLogLevel::Error,
                       "SDK FI runtime ABI mismatch (expected version %llu, table size %zu); pacing remains disabled",
                       static_cast<unsigned long long>(NGFiRuntimeVersion),
                       sizeof(NGFiRuntimeApi));
        return runtime;
    }();
    return api;
}

#if NGLAYER_USE_FRAME_INTERPOLATION
// Only pacing-enabled Vulkan hooks use this accessor; the enable setter validates the table.
static const NGFiRuntimeApi& Runtime()
{
    return *TryRuntime();
}

static NGFiDeviceQueues g_deviceQueues{};

constexpr uint32_t kDefaultGameQueueFamily    = 0;
constexpr uint32_t kDefaultGameQueueIndex     = 0;
constexpr uint32_t kDefaultPresentQueueFamily = 0;
constexpr uint32_t kDefaultPresentQueueIndex  = 1;

struct NGLayerQueueRoleIndices
{
    std::atomic<bool>     enabled{false};
    std::atomic<uint32_t> gameQueueFamily{kDefaultGameQueueFamily};
    std::atomic<uint32_t> gameQueueIndex{kDefaultGameQueueIndex};
    std::atomic<uint32_t> presentQueueFamily{kDefaultPresentQueueFamily};
    std::atomic<uint32_t> presentQueueIndex{kDefaultPresentQueueIndex};
};

static NGLayerQueueRoleIndices g_queueRoleIndices;

enum class QueueHandleSource : uint32_t
{
    None = 0,
    Fallback,
    HookedGetDeviceQueue,
};

struct QueueCaptureState
{
    QueueHandleSource gameSource{QueueHandleSource::None};
    QueueHandleSource presentSource{QueueHandleSource::None};
};

static QueueCaptureState g_queueCaptureState;

static bool GetQueueRoleMatch(uint32_t queueFamilyIndex, uint32_t queueIndex, bool& isGameQueue, bool& isPresentQueue)
{
    isGameQueue    = false;
    isPresentQueue = false;

    if (g_queueRoleIndices.enabled.load(std::memory_order_acquire))
    {
        const uint32_t gameFamily    = g_queueRoleIndices.gameQueueFamily.load(std::memory_order_acquire);
        const uint32_t gameIndex     = g_queueRoleIndices.gameQueueIndex.load(std::memory_order_acquire);
        const uint32_t presentFamily = g_queueRoleIndices.presentQueueFamily.load(std::memory_order_acquire);
        const uint32_t presentIndex  = g_queueRoleIndices.presentQueueIndex.load(std::memory_order_acquire);

        isGameQueue    = queueFamilyIndex == gameFamily && queueIndex == gameIndex;
        isPresentQueue = queueFamilyIndex == presentFamily && queueIndex == presentIndex;
        return true;
    }

    // Legacy queue-role defaults when no explicit indices are configured.
    isGameQueue    = queueFamilyIndex == kDefaultGameQueueFamily && queueIndex == kDefaultGameQueueIndex;
    isPresentQueue = queueFamilyIndex == kDefaultPresentQueueFamily && queueIndex == kDefaultPresentQueueIndex;
    return false;
}

static bool ResolvePreferredQueueIndices(uint32_t& gameFamily, uint32_t& gameIndex, uint32_t& presentFamily, uint32_t& presentIndex)
{
    if (g_queueRoleIndices.enabled.load(std::memory_order_acquire))
    {
        gameFamily    = g_queueRoleIndices.gameQueueFamily.load(std::memory_order_acquire);
        gameIndex     = g_queueRoleIndices.gameQueueIndex.load(std::memory_order_acquire);
        presentFamily = g_queueRoleIndices.presentQueueFamily.load(std::memory_order_acquire);
        presentIndex  = g_queueRoleIndices.presentQueueIndex.load(std::memory_order_acquire);
        return true;
    }

    gameFamily    = kDefaultGameQueueFamily;
    gameIndex     = kDefaultGameQueueIndex;
    presentFamily = kDefaultPresentQueueFamily;
    presentIndex  = kDefaultPresentQueueIndex;
    return false;
}

static bool QueueExistsInCreateInfo(const VkDeviceCreateInfo* pCreateInfo, uint32_t queueFamily, uint32_t queueIndex)
{
    if (!pCreateInfo || !pCreateInfo->pQueueCreateInfos)
        return false;

    for (uint32_t i = 0; i < pCreateInfo->queueCreateInfoCount; ++i)
    {
        const VkDeviceQueueCreateInfo& queueInfo = pCreateInfo->pQueueCreateInfos[i];
        if (queueInfo.flags == 0 && queueInfo.queueFamilyIndex == queueFamily && queueIndex < queueInfo.queueCount)
            return true;
    }
    return false;
}

static bool ResolveQueueForCapture(const VkDeviceCreateInfo* pCreateInfo,
                                   uint32_t                  preferredFamily,
                                   uint32_t                  preferredIndex,
                                   uint32_t                  fallbackFamily,
                                   uint32_t                  fallbackIndex,
                                   uint32_t&                 outFamily,
                                   uint32_t&                 outIndex)
{
    if (QueueExistsInCreateInfo(pCreateInfo, preferredFamily, preferredIndex))
    {
        outFamily = preferredFamily;
        outIndex  = preferredIndex;
        return true;
    }

    if (QueueExistsInCreateInfo(pCreateInfo, fallbackFamily, fallbackIndex))
    {
        outFamily = fallbackFamily;
        outIndex  = fallbackIndex;
        return true;
    }

    if (!pCreateInfo || !pCreateInfo->pQueueCreateInfos)
        return false;

    for (uint32_t i = 0; i < pCreateInfo->queueCreateInfoCount; ++i)
    {
        const VkDeviceQueueCreateInfo& queueInfo = pCreateInfo->pQueueCreateInfos[i];
        if (queueInfo.flags == 0 && queueInfo.queueCount > 0)
        {
            outFamily = queueInfo.queueFamilyIndex;
            outIndex  = 0;
            return true;
        }
    }
    return false;
}

static void CaptureFallbackQueuesForFi(VkPhysicalDevice physicalDevice, VkDevice device, const VkDeviceCreateInfo* pCreateInfo, PFN_vkGetDeviceProcAddr gdpa)
{
    if (g_deviceQueues.vkGameQueue != VK_NULL_HANDLE && g_deviceQueues.vkPresentQueue != VK_NULL_HANDLE)
        return;

    // Vulkan vkGetDeviceProcAddr returns a type-erased PFN_vkVoidFunction pointer that must be cast to PFN_vkGetDeviceQueue.
    PFN_vkGetDeviceQueue getQ = reinterpret_cast<PFN_vkGetDeviceQueue>(gdpa(device, "vkGetDeviceQueue"));
    if (!getQ)
        return;

    uint32_t   gameFamily    = 0;
    uint32_t   gameIndex     = 0;
    uint32_t   presentFamily = 0;
    uint32_t   presentIndex  = 1;
    const bool usingHints    = ResolvePreferredQueueIndices(gameFamily, gameIndex, presentFamily, presentIndex);

    uint32_t selectedGameFamily = gameFamily;
    uint32_t selectedGameIndex  = gameIndex;
    if (!ResolveQueueForCapture(pCreateInfo, gameFamily, gameIndex, 0, 0, selectedGameFamily, selectedGameIndex))
    {
        NGLayerLog(NGLayerLogLevel::Info, "CreateDevice: no queue candidates found in VkDeviceCreateInfo for FI game queue capture");
        return;
    }
    if ((selectedGameFamily != gameFamily || selectedGameIndex != gameIndex) && usingHints)
    {
        NGLayerLog(NGLayerLogLevel::Info,
                   "CreateDevice: explicit game queue (family %u idx %u) unavailable; using family %u idx %u",
                   gameFamily,
                   gameIndex,
                   selectedGameFamily,
                   selectedGameIndex);
    }

    if (g_deviceQueues.vkGameQueue == VK_NULL_HANDLE)
    {
        VkQueue gameQ = VK_NULL_HANDLE;
        getQ(device, selectedGameFamily, selectedGameIndex, &gameQ);
        if (gameQ != VK_NULL_HANDLE)
        {
            g_deviceQueues.vkDevice          = device;
            g_deviceQueues.vkPhysicalDevice  = physicalDevice;
            g_deviceQueues.vkGameQueue       = gameQ;
            g_deviceQueues.vkGameQueueFamily = selectedGameFamily;
            g_queueCaptureState.gameSource   = QueueHandleSource::Fallback;
            NGLayerLog(NGLayerLogLevel::Info,
                       "CreateDevice: fallback gameQ=%p (family %u idx %u)%s",
                       static_cast<const void*>(gameQ),
                       selectedGameFamily,
                       selectedGameIndex,
                       usingHints ? " [explicit role]" : "");
        }
    }

    uint32_t selectedPresentFamily = presentFamily;
    uint32_t selectedPresentIndex  = presentIndex;
    if (!ResolveQueueForCapture(pCreateInfo, presentFamily, presentIndex, selectedGameFamily, selectedGameIndex, selectedPresentFamily, selectedPresentIndex))
    {
        NGLayerLog(NGLayerLogLevel::Info, "CreateDevice: no queue candidates found in VkDeviceCreateInfo for FI present queue capture");
        return;
    }
    if ((selectedPresentFamily != presentFamily || selectedPresentIndex != presentIndex) && usingHints)
    {
        NGLayerLog(NGLayerLogLevel::Info,
                   "CreateDevice: explicit present queue (family %u idx %u) unavailable; using family %u idx %u",
                   presentFamily,
                   presentIndex,
                   selectedPresentFamily,
                   selectedPresentIndex);
    }

    if (g_deviceQueues.vkPresentQueue == VK_NULL_HANDLE)
    {
        VkQueue presentQ = VK_NULL_HANDLE;
        getQ(device, selectedPresentFamily, selectedPresentIndex, &presentQ);
        if (presentQ != VK_NULL_HANDLE)
        {
            g_deviceQueues.vkDevice             = device;
            g_deviceQueues.vkPhysicalDevice     = physicalDevice;
            g_deviceQueues.vkPresentQueue       = presentQ;
            g_deviceQueues.vkPresentQueueFamily = selectedPresentFamily;
            g_queueCaptureState.presentSource   = QueueHandleSource::Fallback;
            NGLayerLog(NGLayerLogLevel::Info,
                       "CreateDevice: fallback presentQ=%p (family %u idx %u)%s",
                       static_cast<const void*>(presentQ),
                       selectedPresentFamily,
                       selectedPresentIndex,
                       usingHints ? " [explicit role]" : "");
        }
        else
        {
            NGLayerLog(NGLayerLogLevel::Info, "CreateDevice: present queue family %u idx %u unavailable", selectedPresentFamily, selectedPresentIndex);
        }
    }
}
#endif

#if defined(_WIN32)
#define NGLAYER_RUNTIME_EXPORT extern "C" __declspec(dllexport)
#else
#define NGLAYER_RUNTIME_EXPORT extern "C" __attribute__((visibility("default")))
#endif

NGLAYER_RUNTIME_EXPORT void NGLayer_SetLogLevel(int level)
{
    NGLayerSetLogLevel(level);
    if (const auto* api = TryRuntime())
        api->setLogLevel(level);
}

NGLAYER_RUNTIME_EXPORT void NGLayer_SetLogTimestamps(bool enabled)
{
    NGLayerSetLogTimestamps(enabled);
    if (const auto* api = TryRuntime())
        api->setLogTimestamps(enabled);
}

#if NGLAYER_USE_FRAME_INTERPOLATION
NGLAYER_RUNTIME_EXPORT void NGLayerRecordPhysicalPresent()
{
    if (const auto* api = TryRuntime())
        api->recordPhysicalPresent();
}

NGLAYER_RUNTIME_EXPORT NGLayerSharedState* NGLayerGetSharedState()
{
    const auto* api = TryRuntime();
    return api ? static_cast<NGLayerSharedState*>(api->getState(NGLayerSharedStateLayout, sizeof(NGLayerSharedState))) : nullptr;
}

NGLAYER_RUNTIME_EXPORT uint64_t NGLayerGetSharedStateSize()
{
    // This unversioned probe shipped only with the incompatible HDR-at-tail
    // layout. Quarantine those consumers; original clients use the legacy getter,
    // and new clients negotiate both layout and size through V1.
    return 0;
}

NGLAYER_RUNTIME_EXPORT NGLayerSharedState* NGLayerGetSharedStateV1(uint64_t layout, uint64_t size)
{
    const auto* api = TryRuntime();
    return api ? static_cast<NGLayerSharedState*>(api->getState(layout, size)) : nullptr;
}
#endif

#undef VK_LAYER_EXPORT
#if defined(_WIN32)
#define VK_LAYER_EXPORT extern "C" __declspec(dllexport)
#else
#define VK_LAYER_EXPORT extern "C"
#endif

#if defined(__ANDROID__) && !defined(NDEBUG)
__attribute__((constructor)) static void NGLayer_OnLibraryLoaded()
{
    NGLayerLog(NGLayerLogLevel::Info, "Arm NG Vulkan layer loaded pid=%d", getpid());
}
#endif

#define LAYER_LOGI(fmt, ...)                                   \
    do                                                         \
    {                                                          \
        NGLayerLog(NGLayerLogLevel::Info, fmt, ##__VA_ARGS__); \
    } while (0)
#define LAYER_LOGE(fmt, ...)                                    \
    do                                                          \
    {                                                           \
        NGLayerLog(NGLayerLogLevel::Error, fmt, ##__VA_ARGS__); \
    } while (0)

// Custom defination of DipatchableTable
struct VkLayerInstanceDispatchTable
{
    PFN_vkGetInstanceProcAddr                     GetInstanceProcAddr                     = nullptr;
    PFN_vkCreateDevice                            CreateDevice                            = nullptr;
    PFN_vkDestroyInstance                         DestroyInstance                         = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties      EnumerateDeviceExtensionProperties      = nullptr;
    PFN_vkGetPhysicalDeviceProperties             GetPhysicalDeviceProperties             = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR GetPhysicalDeviceSurfaceCapabilitiesKHR = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2              GetPhysicalDeviceFeatures2              = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2KHR           GetPhysicalDeviceFeatures2KHR           = nullptr;
};

struct VkLayerDispatchTable
{
    bool                                  PacingEnabled                   = false;
    VkDevice                              Device                          = VK_NULL_HANDLE;
    PFN_vkGetDeviceProcAddr               GetDeviceProcAddr               = nullptr;
    PFN_vkDestroyDevice                   DestroyDevice                   = nullptr;
    PFN_vkDeviceWaitIdle                  DeviceWaitIdle                  = nullptr;
    PFN_vkGetDeviceQueue                  GetDeviceQueue                  = nullptr;
    PFN_vkQueueSubmit                     QueueSubmit                     = nullptr;
    PFN_vkQueueSubmit2                    QueueSubmit2                    = nullptr;
    PFN_vkQueueSubmit2KHR                 QueueSubmit2KHR                 = nullptr;
    PFN_vkQueueBindSparse                 QueueBindSparse                 = nullptr;
    PFN_vkQueueWaitIdle                   QueueWaitIdle                   = nullptr;
    PFN_vkCreateSwapchainKHR              CreateSwapchainKHR              = nullptr;
    PFN_vkDestroySwapchainKHR             DestroySwapchainKHR             = nullptr;
    PFN_vkQueuePresentKHR                 QueuePresentKHR                 = nullptr;
    PFN_vkAcquireNextImageKHR             AcquireNextImageKHR             = nullptr;
    PFN_vkAcquireNextImage2KHR            AcquireNextImage2KHR            = nullptr;
    PFN_vkGetSwapchainImagesKHR           GetSwapchainImagesKHR           = nullptr;
    PFN_vkSetHdrMetadataEXT               SetHdrMetadataEXT               = nullptr;
    PFN_vkGetPastPresentationTimingGOOGLE GetPastPresentationTimingGOOGLE = nullptr;
    PFN_vkGetRefreshCycleDurationGOOGLE   GetRefreshCycleDurationGOOGLE   = nullptr;
};

static VkLayerDispatchTable InitDeviceDispatchTable(VkDevice device, PFN_vkGetDeviceProcAddr gdpa, bool pacingEnabled)
{
    VkLayerDispatchTable table;
    table.PacingEnabled = pacingEnabled;
    table.Device        = device;
    if (!gdpa || device == VK_NULL_HANDLE)
        return table;

    // Vulkan vkGetDeviceProcAddr returns type-erased PFN_vkVoidFunction pointers that must be cast to each command's PFN_vk* signature.
    table.GetDeviceProcAddr               = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gdpa(device, "vkGetDeviceProcAddr"));
    table.DestroyDevice                   = reinterpret_cast<PFN_vkDestroyDevice>(gdpa(device, "vkDestroyDevice"));
    table.DeviceWaitIdle                  = reinterpret_cast<PFN_vkDeviceWaitIdle>(gdpa(device, "vkDeviceWaitIdle"));
    table.GetDeviceQueue                  = reinterpret_cast<PFN_vkGetDeviceQueue>(gdpa(device, "vkGetDeviceQueue"));
    table.QueueSubmit                     = reinterpret_cast<PFN_vkQueueSubmit>(gdpa(device, "vkQueueSubmit"));
    table.QueueSubmit2                    = reinterpret_cast<PFN_vkQueueSubmit2>(gdpa(device, "vkQueueSubmit2"));
    table.QueueSubmit2KHR                 = reinterpret_cast<PFN_vkQueueSubmit2KHR>(gdpa(device, "vkQueueSubmit2KHR"));
    table.QueueBindSparse                 = reinterpret_cast<PFN_vkQueueBindSparse>(gdpa(device, "vkQueueBindSparse"));
    table.QueueWaitIdle                   = reinterpret_cast<PFN_vkQueueWaitIdle>(gdpa(device, "vkQueueWaitIdle"));
    table.CreateSwapchainKHR              = reinterpret_cast<PFN_vkCreateSwapchainKHR>(gdpa(device, "vkCreateSwapchainKHR"));
    table.DestroySwapchainKHR             = reinterpret_cast<PFN_vkDestroySwapchainKHR>(gdpa(device, "vkDestroySwapchainKHR"));
    table.QueuePresentKHR                 = reinterpret_cast<PFN_vkQueuePresentKHR>(gdpa(device, "vkQueuePresentKHR"));
    table.AcquireNextImageKHR             = reinterpret_cast<PFN_vkAcquireNextImageKHR>(gdpa(device, "vkAcquireNextImageKHR"));
    table.AcquireNextImage2KHR            = reinterpret_cast<PFN_vkAcquireNextImage2KHR>(gdpa(device, "vkAcquireNextImage2KHR"));
    table.GetSwapchainImagesKHR           = reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(gdpa(device, "vkGetSwapchainImagesKHR"));
    table.SetHdrMetadataEXT               = reinterpret_cast<PFN_vkSetHdrMetadataEXT>(gdpa(device, "vkSetHdrMetadataEXT"));
    table.GetPastPresentationTimingGOOGLE = reinterpret_cast<PFN_vkGetPastPresentationTimingGOOGLE>(gdpa(device, "vkGetPastPresentationTimingGOOGLE"));
    table.GetRefreshCycleDurationGOOGLE   = reinterpret_cast<PFN_vkGetRefreshCycleDurationGOOGLE>(gdpa(device, "vkGetRefreshCycleDurationGOOGLE"));
    return table;
}

template <typename DispatchableType>
void* GetKey(DispatchableType inst)
{
    return *(void**)inst;
}

std::map<void*, VkLayerInstanceDispatchTable> g_instanceDispatchTable;
std::map<void*, VkLayerDispatchTable>         g_deviceDispatchTable;
std::map<void*, VkPhysicalDevice>             g_physicalDeviceMap;
std::map<void*, VkInstance>                   g_instanceHandleMap;  // dispatch key → VkInstance (used by InitVulkanWrapper)

static constexpr const char* kLayerName = "VK_LAYER_ARM_NG";

#if NGLAYER_USE_FRAME_INTERPOLATION
template <typename DispatchableType, typename Function>
static Function LookupDeviceProc(DispatchableType handle, Function VkLayerDispatchTable::*member, bool* outPacingEnabled = nullptr)
{
    if (outPacingEnabled)
        *outPacingEnabled = false;
    if (handle == VK_NULL_HANDLE)
        return nullptr;

    ScopedLock lock(g_Lock);
    const auto it = g_deviceDispatchTable.find(GetKey(handle));
    if (it == g_deviceDispatchTable.end())
        return nullptr;
    if (outPacingEnabled)
        *outPacingEnabled = it->second.PacingEnabled;
    return it->second.*member;
}

NGLAYER_RUNTIME_EXPORT FfxErrorCode NGLayer_SetPacingEnabled(uint32_t enabled)
{
    ScopedLock lock(g_Lock);
    if (enabled > 1 || g_pacingConfigurationLocked)
        return FFX_ERROR_INVALID_ARGUMENT;
    if (enabled && !TryRuntime())
        return FFX_ERROR_INVALID_VERSION;
    g_pacingEnabled = enabled != 0;
    return FFX_OK;
}
#endif

// ARM extension feature nodes used to query / inject the ARM ML features
// plus their sync2 interaction feature and the SDK's timeline requirement.
//
// VK_ARM_data_graph spec lists these "Extension and Version Dependencies":
//   - Vulkan 1.3
//   - VK_KHR_extended_flags OR VK_KHR_maintenance5
//   - VK_KHR_deferred_host_operations
struct NGFeatureChainNodes
{
    VkPhysicalDeviceFeatures2                             features2;
    VkPhysicalDeviceTensorFeaturesARM                     tensor;
    VkPhysicalDeviceDataGraphFeaturesARM                  graph;
    VkPhysicalDeviceDataGraphOpticalFlowFeaturesARM       opticalFlow;
    VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT replicatedComposites;
    VkPhysicalDeviceSynchronization2Features              sync2;
    VkPhysicalDeviceTimelineSemaphoreFeatures             timeline;

    NGFeatureChainNodes()
    {
        std::memset(&features2, 0, sizeof(features2));
        features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features2.pNext = nullptr;

        std::memset(&tensor, 0, sizeof(tensor));
        tensor.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TENSOR_FEATURES_ARM;
        tensor.pNext = nullptr;

        std::memset(&graph, 0, sizeof(graph));
        graph.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DATA_GRAPH_FEATURES_ARM;
        graph.pNext = nullptr;

        std::memset(&opticalFlow, 0, sizeof(opticalFlow));
        opticalFlow.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DATA_GRAPH_OPTICAL_FLOW_FEATURES_ARM;
        opticalFlow.pNext = nullptr;

        std::memset(&replicatedComposites, 0, sizeof(replicatedComposites));
        replicatedComposites.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_REPLICATED_COMPOSITES_FEATURES_EXT;
        replicatedComposites.pNext = nullptr;

        std::memset(&sync2, 0, sizeof(sync2));
        sync2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
        sync2.pNext = nullptr;

        std::memset(&timeline, 0, sizeof(timeline));
        timeline.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
        timeline.pNext = nullptr;
    }

    void LinkForQuery()
    {
        features2.pNext            = &tensor;
        tensor.pNext               = &graph;
        graph.pNext                = &opticalFlow;
        opticalFlow.pNext          = &replicatedComposites;
        replicatedComposites.pNext = &sync2;
        sync2.pNext                = &timeline;
    }
};

// VK_KHR_extended_flags is brand-new (drafted 2025-12) and may not yet have a
// macro in the SDK headers we build against; use the literal name string.
static constexpr const char* kExtendedFlagsExtName = "VK_KHR_extended_flags";

/**
 * @brief Per-feature yes/no flags for the ARM ML features, their interaction
 *        feature (sync2), and the spec-required dependencies of
 *        VK_ARM_data_graph.
 *
 * The same shape is used in three roles:
 *  - device support (return value of AreExtensionsSupported): does the device
 *    advertise this extension / expose this feature bit?
 *  - already provided by app (return value of AreExtensionsProvidedByApp):
 *    is the feature struct already in pNext, or is the extension name already
 *    in ppEnabledExtensionNames?
 *  - injection request (return value of DecideInjection): should the layer
 *    push this feature struct or extension name into vkCreateDevice?
 *
 * `tensors` / `data_graph` / `sync2` / `timeline_semaphore` are feature-struct kinds: chain presence
 * is checked in pNext.
 * `extended_flags` / `maintenance5` / `deferred_host_operations` are
 * extension-name kinds: chain presence is checked in ppEnabledExtensionNames.
 */
struct ExtensionFlags
{
    bool tensors;
    bool data_graph;
    bool data_graph_shader_module;
    bool data_graph_optical_flow;
    bool shader_replicated_composites;
    bool sync2;
    bool extended_flags;
    bool maintenance5;
    bool deferred_host_operations;
    bool timeline_semaphore;

    bool AnyArmFeature() const
    {
        return tensors || data_graph || data_graph_optical_flow;
    }
    bool AnyMutation() const
    {
        return tensors || data_graph || data_graph_optical_flow || shader_replicated_composites || sync2 || extended_flags || maintenance5 ||
               deferred_host_operations || timeline_semaphore;
    }
};

VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_CreateInstance(const VkInstanceCreateInfo*  pCreateInfo,
                                                           const VkAllocationCallbacks* pAllocator,
                                                           VkInstance*                  pInstance)
{
    LAYER_LOGI("CreateInstance enter: pCreateInfo=%p, pNext=%p", (void*)pCreateInfo, pCreateInfo->pNext);

    VkLayerInstanceCreateInfo* createInfo = (VkLayerInstanceCreateInfo*)pCreateInfo->pNext;

    while (createInfo && (createInfo->sType != VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO || createInfo->function != VK_LAYER_LINK_INFO))
    {
        createInfo = (VkLayerInstanceCreateInfo*)createInfo->pNext;
    }

    if (createInfo == NULL)
    {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    PFN_vkGetInstanceProcAddr gpa = createInfo->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    createInfo->u.pLayerInfo      = createInfo->u.pLayerInfo->pNext;

    PFN_vkCreateInstance createFunc = (PFN_vkCreateInstance)gpa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!createFunc)
    {
        LAYER_LOGE("Failed to resolve vkCreateInstance");
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    VkResult ret = createFunc(pCreateInfo, pAllocator, pInstance);
    if (ret != VK_SUCCESS)
    {
        return ret;
    }

    VkLayerInstanceDispatchTable dispatchTable;
    // Vulkan vkGetInstanceProcAddr returns type-erased PFN_vkVoidFunction pointers that must be cast to each command's PFN_vk* signature.
    dispatchTable.GetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(gpa(*pInstance, "vkGetInstanceProcAddr"));
    dispatchTable.CreateDevice        = reinterpret_cast<PFN_vkCreateDevice>(gpa(*pInstance, "vkCreateDevice"));
    dispatchTable.DestroyInstance     = reinterpret_cast<PFN_vkDestroyInstance>(gpa(*pInstance, "vkDestroyInstance"));
    dispatchTable.EnumerateDeviceExtensionProperties =
        reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(gpa(*pInstance, "vkEnumerateDeviceExtensionProperties"));
    dispatchTable.GetPhysicalDeviceProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gpa(*pInstance, "vkGetPhysicalDeviceProperties"));
    dispatchTable.GetPhysicalDeviceSurfaceCapabilitiesKHR =
        reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(gpa(*pInstance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
    dispatchTable.GetPhysicalDeviceFeatures2    = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gpa(*pInstance, "vkGetPhysicalDeviceFeatures2"));
    dispatchTable.GetPhysicalDeviceFeatures2KHR = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2KHR>(gpa(*pInstance, "vkGetPhysicalDeviceFeatures2KHR"));

    {
        ScopedLock l(g_Lock);
        g_instanceDispatchTable[GetKey(*pInstance)] = dispatchTable;
        g_instanceHandleMap[GetKey(*pInstance)]     = *pInstance;
    }

    return ret;
}

VK_LAYER_EXPORT void VKAPI_CALL NGLayer_DestroyInstance(VkInstance instance, const VkAllocationCallbacks* pAllocator)
{
    PFN_vkDestroyInstance destroy = nullptr;
    {
        ScopedLock l(g_Lock);
        auto       it = g_instanceDispatchTable.find(GetKey(instance));
        if (it != g_instanceDispatchTable.end())
        {
            destroy = it->second.DestroyInstance;
            g_instanceDispatchTable.erase(it);
        }
        g_instanceHandleMap.erase(GetKey(instance));
    }

    if (destroy)
    {
        destroy(instance, pAllocator);
    }
}

#if defined(__ANDROID__)
VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_CreateAndroidSurfaceKHR(VkInstance                           instance,
                                                                    const VkAndroidSurfaceCreateInfoKHR* pCreateInfo,
                                                                    const VkAllocationCallbacks*         pAllocator,
                                                                    VkSurfaceKHR*                        pSurface)
{
    PFN_vkCreateAndroidSurfaceKHR fn = nullptr;
    {
        ScopedLock l(g_Lock);
        auto       it = g_instanceDispatchTable.find(GetKey(instance));
        if (it != g_instanceDispatchTable.end())
            fn = reinterpret_cast<PFN_vkCreateAndroidSurfaceKHR>(
                it->second.GetInstanceProcAddr ? it->second.GetInstanceProcAddr(instance, "vkCreateAndroidSurfaceKHR") : nullptr);
    }
    if (!fn)
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkResult result = fn(instance, pCreateInfo, pAllocator, pSurface);
    if (result == VK_SUCCESS && pCreateInfo && pCreateInfo->window)
    {
        g_nativeWindow = pCreateInfo->window;
        LAYER_LOGI("CreateAndroidSurfaceKHR: captured ANativeWindow=%p", static_cast<const void*>(g_nativeWindow));
    }
    return result;
}
#endif

static bool HasExtension(const std::vector<VkExtensionProperties>& extensions, const char* name)
{
    for (auto const& extension : extensions)
        if (strcmp(extension.extensionName, name) == 0)
            return true;
    return false;
}

static bool HasExtension(const std::vector<const char*>& extensions, const char* name)
{
    for (const char* extensionName : extensions)
        if (extensionName && strcmp(extensionName, name) == 0)
            return true;
    return false;
}

namespace ng_layer
{
    constexpr size_t kMaxDeviceChainDepth = 256;
}  // namespace ng_layer

static bool ValidateDeviceCreateChain(const void* pNext)
{
    const VkBaseInStructure* visited[ng_layer::kMaxDeviceChainDepth]{};
    const VkBaseInStructure* it    = reinterpret_cast<const VkBaseInStructure*>(pNext);
    size_t                   depth = 0;
    for (; it != nullptr && depth < ng_layer::kMaxDeviceChainDepth; it = it->pNext, ++depth)
    {
        for (size_t i = 0; i < depth; ++i)
        {
            if (visited[i] == it)
            {
                LAYER_LOGE("pNext chain contains a cycle");
                return false;
            }
        }
        visited[depth] = it;
    }

    if (it != nullptr)
    {
        LAYER_LOGE("pNext chain exceeds maximum supported depth (%zu)", ng_layer::kMaxDeviceChainDepth);
        return false;
    }

    return true;
}

static const VkBaseInStructure* FindTypedStructure(const void* pNext, VkStructureType target)
{
    // All callers validate the entire create chain before lookup, including nodes
    // after the target. The local bound also prevents accidental unbounded reuse.
    size_t depth = 0;
    for (const VkBaseInStructure* it = reinterpret_cast<const VkBaseInStructure*>(pNext); it != nullptr && depth < ng_layer::kMaxDeviceChainDepth;
         it                          = it->pNext, ++depth)
    {
        if (it->sType == target)
            return it;
    }

    return nullptr;
}

/**
 * @brief Query which of the layer-known features/extensions the device exposes.
 *
 * @param physicalDevice Target physical device.
 * @param table Instance dispatch table used for downstream Vulkan calls.
 * @param deviceApiVersion VkPhysicalDeviceProperties::apiVersion of the device.
 * @return ExtensionFlags  Per-feature device-support flags.
 */
static ExtensionFlags AreExtensionsSupported(VkPhysicalDevice physicalDevice, const VkLayerInstanceDispatchTable& table, uint32_t deviceApiVersion)
{
    NGFeatureChainNodes features;
    features.LinkForQuery();

    if (table.GetPhysicalDeviceFeatures2)
    {
        table.GetPhysicalDeviceFeatures2(physicalDevice, &features.features2);
    }
    else if (table.GetPhysicalDeviceFeatures2KHR)
    {
        table.GetPhysicalDeviceFeatures2KHR(physicalDevice, &features.features2);
    }

    std::vector<VkExtensionProperties> extensions;
    if (table.EnumerateDeviceExtensionProperties)
    {
        uint32_t count = 0;
        table.EnumerateDeviceExtensionProperties(physicalDevice, nullptr, &count, nullptr);
        extensions.resize(count);
        table.EnumerateDeviceExtensionProperties(physicalDevice, nullptr, &count, extensions.data());
    }

    ExtensionFlags out{};
    out.tensors =
        HasExtension(extensions, VK_ARM_TENSORS_EXTENSION_NAME) && features.tensor.tensors == VK_TRUE && features.tensor.shaderTensorAccess == VK_TRUE;
    out.data_graph               = HasExtension(extensions, VK_ARM_DATA_GRAPH_EXTENSION_NAME) && features.graph.dataGraph == VK_TRUE;
    out.data_graph_shader_module = out.data_graph && features.graph.dataGraphShaderModule == VK_TRUE;
    out.data_graph_optical_flow =
        HasExtension(extensions, VK_ARM_DATA_GRAPH_OPTICAL_FLOW_EXTENSION_NAME) && features.opticalFlow.dataGraphOpticalFlow == VK_TRUE;
    out.shader_replicated_composites =
        HasExtension(extensions, VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME) && features.replicatedComposites.shaderReplicatedComposites == VK_TRUE;
    out.sync2                    = (deviceApiVersion >= VK_API_VERSION_1_3) || HasExtension(extensions, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
    out.extended_flags           = HasExtension(extensions, kExtendedFlagsExtName);
    out.maintenance5             = HasExtension(extensions, VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
    out.deferred_host_operations = HasExtension(extensions, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
    out.timeline_semaphore       = features.timeline.timelineSemaphore == VK_TRUE && HasExtension(extensions, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
    return out;
}

/**
 * @brief Has the application already provided each known feature/extension?
 *
 * For feature-struct kinds (tensors, data_graph): true iff the
 * matching `VkStructureType` is present in the incoming pNext chain.
 * 
 * For sync2 we accept either `VkPhysicalDeviceSynchronization2Features` or
 * `VkPhysicalDeviceVulkan13Features` (the latter subsumes sync2; per
 * VUID-VkDeviceCreateInfo-pNext-06532 the two structs cannot coexist).
 * 
 * For extension-name kinds (extended_flags, maintenance5,
 * deferred_host_operations): true iff the name is already in
 * ppEnabledExtensionNames.
 */
static ExtensionFlags AreExtensionsProvidedByApp(const VkDeviceCreateInfo* pCreateInfo)
{
    ExtensionFlags out{};

    // Feature-struct kinds: scan the whole pNext chain. Vulkan allows feature
    // structs to live either under VkPhysicalDeviceFeatures2 or directly off
    // VkDeviceCreateInfo.pNext, so anchoring the search under features2 only
    // would miss valid placements and let us emit a duplicate sType.
    out.tensors                 = FindTypedStructure(pCreateInfo->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TENSOR_FEATURES_ARM) != nullptr;
    out.data_graph              = FindTypedStructure(pCreateInfo->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DATA_GRAPH_FEATURES_ARM) != nullptr;
    out.data_graph_optical_flow = FindTypedStructure(pCreateInfo->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DATA_GRAPH_OPTICAL_FLOW_FEATURES_ARM) != nullptr;
    out.shader_replicated_composites =
        FindTypedStructure(pCreateInfo->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_REPLICATED_COMPOSITES_FEATURES_EXT) != nullptr;

    // Either Sync2Features or Vulkan13Features satisfies carrier presence
    // (single-sType rule + VUID-06532 forbidding both in the same chain).
    out.sync2 = FindTypedStructure(pCreateInfo->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES) != nullptr ||
                FindTypedStructure(pCreateInfo->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) != nullptr;
    // Preserve app-owned timeline carriers and their values, including VK_FALSE.
    out.timeline_semaphore = FindTypedStructure(pCreateInfo->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES) != nullptr ||
                             FindTypedStructure(pCreateInfo->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) != nullptr;

    // Extension-name kinds.
    std::vector<const char*> extensions;
    if (pCreateInfo->enabledExtensionCount > 0)
    {
        if (pCreateInfo->ppEnabledExtensionNames == nullptr)
            return out;
        extensions.assign(pCreateInfo->ppEnabledExtensionNames, pCreateInfo->ppEnabledExtensionNames + pCreateInfo->enabledExtensionCount);
    }
    out.extended_flags           = HasExtension(extensions, kExtendedFlagsExtName);
    out.maintenance5             = HasExtension(extensions, VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
    out.deferred_host_operations = HasExtension(extensions, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
    return out;
}

static bool IsAppSync2Enabled(const VkDeviceCreateInfo* pCreateInfo)
{
    const auto* sync2 = reinterpret_cast<const VkPhysicalDeviceSynchronization2Features*>(
        FindTypedStructure(pCreateInfo->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES));
    const auto* v13 = reinterpret_cast<const VkPhysicalDeviceVulkan13Features*>(
        FindTypedStructure(pCreateInfo->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES));

    if (sync2 && sync2->synchronization2 != VK_TRUE)
    {
        LAYER_LOGE(
            "CreateDevice: Vulkan ML requires synchronization2, but app-provided VkPhysicalDeviceSynchronization2Features sets synchronization2=VK_FALSE; "
            "Vulkan ML features are not enabled and may not work properly");
        return false;
    }

    if (v13 && v13->synchronization2 != VK_TRUE)
    {
        LAYER_LOGE(
            "CreateDevice: Vulkan ML requires synchronization2, but app-provided VkPhysicalDeviceVulkan13Features sets synchronization2=VK_FALSE; "
            "Vulkan ML features are not enabled and may not work properly");
        return false;
    }

    return true;
}

/**
 * @brief Decide whether ARM feature structs and the spec-required dependency
 *        extension names should be injected into vkCreateDevice.
 *
 * VK_ARM_data_graph "Extension and Version Dependencies" require:
 *   - Vulkan 1.3
 *   - VK_KHR_extended_flags OR VK_KHR_maintenance5
 *   - VK_KHR_deferred_host_operations
 *
 * If the device's apiVersion is < 1.3 the spec is not satisfied even if the
 * device advertises the ARM extensions, so this function returns all-false
 * and CreateDevice falls back to passthrough.
 *
 * tensor / data_graph: injected when both ARM features are device-supported
 * and the matching feature struct is not already in the incoming pNext chain.
 * The Vulkan pNext chain is a flat singly-linked list; tensor / data_graph /
 * sync2 each carry a unique sType and may live anywhere in the chain (with
 * or without a sibling VkPhysicalDeviceFeatures2). CreateDevice splices our
 * standalone nodes onto pCreateInfo->pNext directly when the app already
 * supplied a features2, and only prepends its own features2 (to absorb
 * pEnabledFeatures) when the app did not.
 *
 * sync2 / extended_flags / maintenance5 / deferred_host_operations: injected when at
 * least one ARM feature is being injected, the device advertises the extension,
 * and the application has not already enabled it via ppEnabledExtensionNames.
 * Between extended_flags and maintenance5 we prefer maintenance5 (broader,
 * widely deployed) and only fall back to extended_flags when only the latter
 * is available; if the app already enables either, no injection happens.
 *
 * @param pCreateInfo  Incoming VkDeviceCreateInfo.
 * @param physicalDevice  Target physical device.
 * @param table  Instance dispatch table for feature queries.
 * @param deviceApiVersion  VkPhysicalDeviceProperties::apiVersion of the device.
 * @param extensions Enabled extension names, augmented with missing timeline support.
 * @return ExtensionFlags Injection flags, including supported timeline semaphore additions.
 */
static ExtensionFlags DecideInjection(const VkDeviceCreateInfo*           pCreateInfo,
                                      VkPhysicalDevice                    physicalDevice,
                                      const VkLayerInstanceDispatchTable& table,
                                      uint32_t                            deviceApiVersion,
                                      std::vector<const char*>&           extensions)
{
    ExtensionFlags out{};

    // Hard spec gate: VK_ARM_data_graph requires Vulkan 1.3.
    if (deviceApiVersion < VK_API_VERSION_1_3)
    {
        LAYER_LOGI("CreateDevice: device apiVersion=0x%08x < 1.3; skip ARM injection per VK_ARM_data_graph dep", deviceApiVersion);
        return out;
    }

    const ExtensionFlags supported = AreExtensionsSupported(physicalDevice, table, deviceApiVersion);

    // Keep passthrough behavior on unsupported platforms: if either ARM feature
    // is unsupported, do not add any ARM extension/feature chain nodes.
    if (!supported.tensors || !supported.data_graph)
    {
        return out;
    }

    const ExtensionFlags provided = AreExtensionsProvidedByApp(pCreateInfo);

    // Do not inject duplicates if the feature structs are already in the chain.
    out.tensors                  = !provided.tensors;
    out.data_graph               = !provided.data_graph;
    out.data_graph_shader_module = out.data_graph && supported.data_graph_shader_module;

    // Optional advanced ARM features: only inject when the device supports them
    // AND the app has not already supplied the feature struct. Not injecting
    // them does not affect the base tensor/data_graph path.
    out.data_graph_optical_flow = supported.data_graph_optical_flow && !provided.data_graph_optical_flow;

    if (out.AnyArmFeature() && provided.sync2 && !IsAppSync2Enabled(pCreateInfo))
    {
        return {};
    }

    // Complete the KHR path even when the app already supplies the feature carrier.
    if (supported.timeline_semaphore)
    {
        if (!HasExtension(extensions, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME))
        {
            extensions.push_back(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
            LAYER_LOGI("CreateDevice: will inject %s into enabled extensions list", VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
        }
        out.timeline_semaphore = !provided.timeline_semaphore;
    }

    if (!out.AnyArmFeature())
    {
        return out;
    }

    out.shader_replicated_composites = supported.shader_replicated_composites && !provided.shader_replicated_composites;
    out.sync2                        = supported.sync2 && !provided.sync2;

    // Spec-required dependency extension names. Prefer maintenance5 over
    // extended_flags (the spec allows either, maintenance5 is broader and more
    // widely deployed). If the app already enables either one, skip both.
    if (!provided.maintenance5 && !provided.extended_flags)
    {
        if (supported.maintenance5)
        {
            out.maintenance5 = true;
        }
        else if (supported.extended_flags)
        {
            out.extended_flags = true;
        }
        else
        {
            LAYER_LOGE("CreateDevice: device supports neither VK_KHR_maintenance5 nor VK_KHR_extended_flags; VK_ARM_data_graph dep unsatisfiable");
        }
    }

    out.deferred_host_operations = supported.deferred_host_operations && !provided.deferred_host_operations;
    if (!supported.deferred_host_operations && !provided.deferred_host_operations)
    {
        LAYER_LOGE("CreateDevice: device does not advertise VK_KHR_deferred_host_operations; VK_ARM_data_graph dep unsatisfiable");
    }

    return out;
}

/**
 * @brief Build the new pNext chain head used for the cloned VkDeviceCreateInfo.
 *
 * The Vulkan pNext chain is a flat singly-linked list: every feature struct
 * carries a unique sType and the loader/driver scans the whole list. There
 * is no requirement that ARM feature structs sit "under" features2.
 *
 * Two cases:
 *  - `hasFeatures2 == false`: the layer prepends its own local features2
 *    (which the caller has populated from `pCreateInfo->pEnabledFeatures`),
 *    then prepends each requested ARM feature struct on top. The caller is
 *    responsible for clearing `pEnabledFeatures` on the cloned create-info
 *    afterwards (since features2 supersedes it).
 *  - `hasFeatures2 == true`: the app already owns the features2 in its
 *    pNext chain. We must NOT add a second one (single-sType rule), so we
 *    simply prepend the requested ARM feature structs onto pCreateInfo->pNext
 *    directly. The app's features2 + (per spec VUID-pNext-00373) NULL
 *    `pEnabledFeatures` are preserved untouched.
 *
 * Spec dependency extensions (extended_flags / maintenance5 /
 * deferred_host_operations) are extension-name only and are appended to
 * ppEnabledExtensionNames in CreateDevice; they do not need feature structs
 * here.
 *
 * @param originalPNext Original device-create pNext chain head (read-only).
 * @param inject        Requested injection flags.
 * @param hasFeatures2  True iff the app already has a features2 in its chain.
 * @param nodes         Local storage for feature structs used to build the chain.
 * @return const void*  Pointer to the new pNext head.
 */
static const void* BuildEnabledFeaturesChain(const void* originalPNext, const ExtensionFlags& inject, bool hasFeatures2, NGFeatureChainNodes& nodes)
{
    assert(inject.AnyMutation());

    // Start with the original chain as the tail; the const_cast is safe
    // because we never mutate any node we did not allocate ourselves.
    VkBaseOutStructure* head = reinterpret_cast<VkBaseOutStructure*>(const_cast<void*>(originalPNext));

    auto prepend = [&head](VkBaseOutStructure* node) {
        node->pNext = head;
        head        = node;
    };

    if (inject.tensors)
    {
        nodes.tensor.tensors            = VK_TRUE;
        nodes.tensor.shaderTensorAccess = VK_TRUE;
        prepend(reinterpret_cast<VkBaseOutStructure*>(&nodes.tensor));
        LAYER_LOGI("CreateDevice: injecting VkPhysicalDeviceTensorFeaturesARM");
    }

    if (inject.data_graph)
    {
        nodes.graph.dataGraph             = VK_TRUE;
        nodes.graph.dataGraphShaderModule = inject.data_graph_shader_module ? VK_TRUE : VK_FALSE;
        prepend(reinterpret_cast<VkBaseOutStructure*>(&nodes.graph));
        LAYER_LOGI("CreateDevice: injecting VkPhysicalDeviceDataGraphFeaturesARM");
    }

    if (inject.data_graph_optical_flow)
    {
        nodes.opticalFlow.dataGraphOpticalFlow = VK_TRUE;
        prepend(reinterpret_cast<VkBaseOutStructure*>(&nodes.opticalFlow));
        LAYER_LOGI("CreateDevice: injecting VkPhysicalDeviceDataGraphOpticalFlowFeaturesARM");
    }

    if (inject.shader_replicated_composites)
    {
        nodes.replicatedComposites.shaderReplicatedComposites = VK_TRUE;
        prepend(reinterpret_cast<VkBaseOutStructure*>(&nodes.replicatedComposites));
        LAYER_LOGI("CreateDevice: injecting VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT");
    }

    if (inject.sync2)
    {
        nodes.sync2.synchronization2 = VK_TRUE;
        prepend(reinterpret_cast<VkBaseOutStructure*>(&nodes.sync2));
        LAYER_LOGI("CreateDevice: injecting VkPhysicalDeviceSynchronization2Features");
    }

    if (inject.timeline_semaphore)
    {
        nodes.timeline.timelineSemaphore = VK_TRUE;
        prepend(reinterpret_cast<VkBaseOutStructure*>(&nodes.timeline));
        LAYER_LOGI("CreateDevice: injecting VkPhysicalDeviceTimelineSemaphoreFeatures");
    }

    // Only prepend our own features2 head when the app didn't already supply
    // one. Single-sType rule forbids two features2 in the same chain.
    if (!hasFeatures2)
    {
        nodes.features2.pNext = head;
        head                  = reinterpret_cast<VkBaseOutStructure*>(&nodes.features2);
    }

    return head;
}

VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_CreateDevice(VkPhysicalDevice             physicalDevice,
                                                         const VkDeviceCreateInfo*    pCreateInfo,
                                                         const VkAllocationCallbacks* pAllocator,
                                                         VkDevice*                    pDevice)
{
    if (pCreateInfo == nullptr || pDevice == nullptr)
    {
        LAYER_LOGE("CreateDevice: null create info or output device");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pCreateInfo->enabledExtensionCount > 0 && pCreateInfo->ppEnabledExtensionNames == nullptr)
    {
        LAYER_LOGE("CreateDevice: non-zero enabledExtensionCount with null ppEnabledExtensionNames");
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    if (!ValidateDeviceCreateChain(pCreateInfo->pNext))
    {
        LAYER_LOGE("CreateDevice: rejecting malformed pNext chain");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    LAYER_LOGI("CreateDevice enter: phys=%p, pNext=%p, extCount=%u", (void*)physicalDevice, pCreateInfo->pNext, pCreateInfo->enabledExtensionCount);

    VkLayerDeviceCreateInfo* createInfo = (VkLayerDeviceCreateInfo*)pCreateInfo->pNext;

    while (createInfo && (createInfo->sType != VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO || createInfo->function != VK_LAYER_LINK_INFO))
    {
        createInfo = (VkLayerDeviceCreateInfo*)createInfo->pNext;
    }

    if (createInfo == NULL)
    {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    PFN_vkGetDeviceProcAddr gdpa = createInfo->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    createInfo->u.pLayerInfo     = createInfo->u.pLayerInfo->pNext;  // move to next layer

    VkLayerInstanceDispatchTable idt;
    {
        ScopedLock l(g_Lock);
        auto       it = g_instanceDispatchTable.find(GetKey(physicalDevice));
        if (it == g_instanceDispatchTable.end())
        {
            LAYER_LOGE("No instance dispatch table for physicalDevice=%p", (void*)physicalDevice);
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        idt = it->second;
    }

    // Query device apiVersion once: needed below to gate ARM injection per
    // VK_ARM_data_graph spec dependency on Vulkan 1.3.
    VkPhysicalDeviceProperties deviceProps{};
    if (idt.GetPhysicalDeviceProperties)
    {
        idt.GetPhysicalDeviceProperties(physicalDevice, &deviceProps);
    }
    const uint32_t deviceApiVersion = deviceProps.apiVersion;

    auto injectIt = [](bool flag, const char* name, std::vector<const char*>& list) {
        if (flag && !HasExtension(list, name))
        {
            list.push_back(name);
            LAYER_LOGI("CreateDevice: will inject %s into enabled extensions list", name);
        }
    };

    std::vector<const char*> extensions(pCreateInfo->ppEnabledExtensionNames, pCreateInfo->ppEnabledExtensionNames + pCreateInfo->enabledExtensionCount);
    ExtensionFlags           inject = DecideInjection(pCreateInfo, physicalDevice, idt, deviceApiVersion, extensions);
    injectIt(inject.tensors, VK_ARM_TENSORS_EXTENSION_NAME, extensions);
    injectIt(inject.data_graph, VK_ARM_DATA_GRAPH_EXTENSION_NAME, extensions);
    injectIt(inject.data_graph_optical_flow, VK_ARM_DATA_GRAPH_OPTICAL_FLOW_EXTENSION_NAME, extensions);
    injectIt(inject.shader_replicated_composites, VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME, extensions);
    // Need not to inject VK_KHR_synchronization2 because we hard-gate to deviceApiVersion >= 1.3 above, where sync2 is core and does not require an extension name.

    // DecideInjection has already chosen at most one of the (extended_flags, maintenance5)
    // pair (preferring maintenance5) and only set the bits the device supports.
    injectIt(inject.maintenance5, VK_KHR_MAINTENANCE_5_EXTENSION_NAME, extensions);
    injectIt(inject.extended_flags, kExtendedFlagsExtName, extensions);
    injectIt(inject.deferred_host_operations, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, extensions);

    PFN_vkCreateDevice createFunc = idt.CreateDevice;
    if (!createFunc)
    {
        LAYER_LOGE("Failed to resolve vkCreateDevice from instance dispatch table");
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    bool pacingEnabled = false;
#if NGLAYER_USE_FRAME_INTERPOLATION
    {
        ScopedLock lock(g_Lock);
        g_pacingConfigurationLocked = true;
        pacingEnabled               = g_pacingEnabled;
    }
#endif

    const VkDeviceCreateInfo* effectiveInfo = pCreateInfo;

    // If no ARM extension/feature mutation is requested, preserve app behavior by
    // passing VkDeviceCreateInfo through untouched.
    if (!inject.AnyMutation() && extensions.size() == pCreateInfo->enabledExtensionCount)
    {
        LAYER_LOGI("CreateDevice passthrough: no ARM extension or feature mutation");

#if defined(__ANDROID__)
        // FI queue capture uses the application's requested queues and configured
        // role indices, with fallback when a preferred queue is unavailable.
#endif
        VkResult ret = createFunc(physicalDevice, effectiveInfo, pAllocator, pDevice);
        if (ret != VK_SUCCESS)
        {
            LAYER_LOGE("Failed to create device");
            return ret;
        }
        const VkLayerDispatchTable table = InitDeviceDispatchTable(*pDevice, gdpa, pacingEnabled);

        {
            ScopedLock l(g_Lock);
            g_deviceDispatchTable[GetKey(*pDevice)] = table;
            g_physicalDeviceMap[GetKey(*pDevice)]   = physicalDevice;
        }

#if NGLAYER_USE_FRAME_INTERPOLATION
        if (pacingEnabled)
        {
            bool       fiWrapperReady = false;
            VkInstance vkInstance     = VK_NULL_HANDLE;
            {
                ScopedLock l(g_Lock);
                auto       instIt = g_instanceHandleMap.find(GetKey(physicalDevice));
                if (instIt != g_instanceHandleMap.end())
                    vkInstance = instIt->second;
            }
            if (vkInstance != VK_NULL_HANDLE)
            {
                VkDeviceContext deviceContext{};
                deviceContext.vkDevice              = *pDevice;
                deviceContext.vkPhysicalDevice      = physicalDevice;
                deviceContext.vkDeviceProcAddr      = gdpa;
                deviceContext.vkInstance            = vkInstance;
                deviceContext.vkGetInstanceProcAddr = idt.GetInstanceProcAddr;
                if (Runtime().initialize(&deviceContext))
                {
                    fiWrapperReady = true;
                    LAYER_LOGI("CreateDevice: InitVulkanWrapper succeeded for device %p", static_cast<const void*>(*pDevice));
                }
                else
                    LAYER_LOGE("CreateDevice: InitVulkanWrapper failed for device %p", static_cast<const void*>(*pDevice));
            }
            else
            {
                LAYER_LOGE("CreateDevice: no VkInstance for physicalDevice %p; skipping InitVulkanWrapper", static_cast<const void*>(physicalDevice));
            }
            if (!fiWrapperReady)
            {
                Runtime().initialize(nullptr);
                LAYER_LOGE("CreateDevice: FI disabled for this device because InitVulkanWrapper was unavailable");
            }
            CaptureFallbackQueuesForFi(physicalDevice, *pDevice, pCreateInfo, gdpa);
        }
#endif
        return VK_SUCCESS;
    }

    // Build a local feature chain that can inject requested ARM feature structs.
    // If the app already owns a features2 in its pNext chain we must not add
    // another one (single-sType rule); we then splice our standalone nodes
    // onto pCreateInfo->pNext directly and leave pEnabledFeatures alone
    // (per VUID-VkDeviceCreateInfo-pNext-00373 it is required to be NULL
    // whenever a features2 is in pNext).
    const bool hasFeatures2 = FindTypedStructure(pCreateInfo->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) != nullptr;

    NGFeatureChainNodes createFeatures;
    if (!hasFeatures2 && pCreateInfo->pEnabledFeatures != nullptr)
    {
        createFeatures.features2.features = *pCreateInfo->pEnabledFeatures;
    }

    const void* head = inject.AnyMutation() ? BuildEnabledFeaturesChain(pCreateInfo->pNext, inject, hasFeatures2, createFeatures) : pCreateInfo->pNext;

    VkDeviceCreateInfo cloned      = *effectiveInfo;
    cloned.pNext                   = head;
    cloned.enabledExtensionCount   = static_cast<uint32_t>(extensions.size());
    cloned.ppEnabledExtensionNames = extensions.empty() ? nullptr : extensions.data();
    if (!hasFeatures2 && inject.AnyMutation())
    {
        // pEnabledFeatures was absorbed into our local features2 head.
        cloned.pEnabledFeatures = nullptr;
    }
    // else: app's features2 dictates feature enablement; pEnabledFeatures
    //       is required to be NULL by VUID-pNext-00373 in that case, so
    //       keep it untouched.

    VkResult ret = createFunc(physicalDevice, &cloned, pAllocator, pDevice);
    if (ret != VK_SUCCESS)
    {
        LAYER_LOGE("Failed to create device");
        return ret;
    }

    const VkLayerDispatchTable table = InitDeviceDispatchTable(*pDevice, gdpa, pacingEnabled);

    {
        ScopedLock l(g_Lock);
        g_deviceDispatchTable[GetKey(*pDevice)] = table;
        g_physicalDeviceMap[GetKey(*pDevice)]   = physicalDevice;
    }

#if NGLAYER_USE_FRAME_INTERPOLATION
    if (pacingEnabled)
    {
        bool       fiWrapperReady = false;
        VkInstance vkInstance     = VK_NULL_HANDLE;
        {
            ScopedLock l(g_Lock);
            auto       instIt = g_instanceHandleMap.find(GetKey(physicalDevice));
            if (instIt != g_instanceHandleMap.end())
                vkInstance = instIt->second;
        }
        if (vkInstance != VK_NULL_HANDLE)
        {
            VkDeviceContext deviceContext{};
            deviceContext.vkDevice              = *pDevice;
            deviceContext.vkPhysicalDevice      = physicalDevice;
            deviceContext.vkDeviceProcAddr      = gdpa;
            deviceContext.vkInstance            = vkInstance;
            deviceContext.vkGetInstanceProcAddr = idt.GetInstanceProcAddr;
            if (Runtime().initialize(&deviceContext))
            {
                fiWrapperReady = true;
                LAYER_LOGI("CreateDevice: InitVulkanWrapper succeeded for device %p", static_cast<const void*>(*pDevice));
            }
            else
                LAYER_LOGE("CreateDevice: InitVulkanWrapper failed for device %p", static_cast<const void*>(*pDevice));
        }
        else
        {
            LAYER_LOGE("CreateDevice: no VkInstance for physicalDevice %p; skipping InitVulkanWrapper", static_cast<const void*>(physicalDevice));
        }
        if (!fiWrapperReady)
        {
            Runtime().initialize(nullptr);
            LAYER_LOGE("CreateDevice: FI disabled for this device because InitVulkanWrapper was unavailable");
        }
        CaptureFallbackQueuesForFi(physicalDevice, *pDevice, pCreateInfo, gdpa);
    }
#endif

    return ret;
}

VK_LAYER_EXPORT void VKAPI_CALL NGLayer_DestroyDevice(VkDevice device, const VkAllocationCallbacks* pAllocator)
{
    if (device == VK_NULL_HANDLE)
        return;
#if NGLAYER_USE_FRAME_INTERPOLATION
    bool pacingEnabled = false;
    (void)LookupDeviceProc(device, &VkLayerDispatchTable::DestroyDevice, &pacingEnabled);
    if (pacingEnabled)
        Runtime().shutdownDevice(device);
    {
        ScopedLock lock(g_Lock);
        if (g_deviceQueues.vkDevice == device)
        {
            g_deviceQueues      = {};
            g_queueCaptureState = {};
        }
    }
#endif

    PFN_vkDestroyDevice destroy = nullptr;
    {
        ScopedLock l(g_Lock);
        auto       it = g_deviceDispatchTable.find(GetKey(device));

        if (it != g_deviceDispatchTable.end())
        {
            destroy = it->second.DestroyDevice;
            g_deviceDispatchTable.erase(it);
        }
        g_physicalDeviceMap.erase(GetKey(device));
    }

    if (destroy)
    {
        destroy(device, pAllocator);
    }
}

VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_EnumerateInstanceLayerProperties(uint32_t* pPropertyCount, VkLayerProperties* pProperties)
{
    return EnumerateNGLayerProperties(kLayerName, pPropertyCount, pProperties);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_EnumerateDeviceLayerProperties(VkPhysicalDevice   physicalDevice,
                                                                           uint32_t*          pPropertyCount,
                                                                           VkLayerProperties* pProperties)
{
    return NGLayer_EnumerateInstanceLayerProperties(pPropertyCount, pProperties);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_EnumerateInstanceExtensionProperties(const char*            pLayerName,
                                                                                 uint32_t*              pPropertyCount,
                                                                                 VkExtensionProperties* pProperties)
{
    if (pLayerName && strcmp(pLayerName, kLayerName) != 0)
    {
        return VK_ERROR_LAYER_NOT_PRESENT;
    }

    // If the pLayerName is NULL, it means a global query for all extensions.
    // If it's not NULL and matches our layer name, it means a query for our layer's extensions.
    if (pPropertyCount)
        *pPropertyCount = 0;

    return VK_SUCCESS;
}

VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_EnumerateDeviceExtensionProperties(VkPhysicalDevice       physicalDevice,
                                                                               const char*            pLayerName,
                                                                               uint32_t*              pPropertyCount,
                                                                               VkExtensionProperties* pProperties)
{
    // Return empty for two cases:
    //   - own-layer query: we expose no device extensions.
    //   - VK_NULL_HANDLE: no valid device to query regardless of pLayerName.
    if (physicalDevice == VK_NULL_HANDLE || (pLayerName != nullptr && strcmp(pLayerName, kLayerName) == 0))
    {
        if (pPropertyCount)
            *pPropertyCount = 0;
        return VK_SUCCESS;
    }

    PFN_vkEnumerateDeviceExtensionProperties enumerateDeviceExtensionProperties = nullptr;
    {
        ScopedLock l(g_Lock);
        auto       it = g_instanceDispatchTable.find(GetKey(physicalDevice));
        if (it == g_instanceDispatchTable.end() || !it->second.EnumerateDeviceExtensionProperties)
            return VK_ERROR_INITIALIZATION_FAILED;
        enumerateDeviceExtensionProperties = it->second.EnumerateDeviceExtensionProperties;
    }
    return enumerateDeviceExtensionProperties(physicalDevice, pLayerName, pPropertyCount, pProperties);
}

#if NGLAYER_USE_FRAME_INTERPOLATION
// Producer-supplied generated-image handoff contract for FI output copies.
// When no ready, non-null, size-compatible handoff image is available (and direct
// output is not active), the FI callback returns an error so the interpolated
// output is omitted rather than copying presentColor.
//
// The SDK creates replacement backbuffers and FI outputs with the same format,
// extent and sample count. The producer must provide a same-device, single-sample
// 2D color handoff image matching those properties, with TRANSFER_SRC usage and
// the final color encoding. This copy performs no format or color conversion.
// A bare VkImage exposes no query for these properties; the handoff relies on
// the producer contract, not on imageFormat, which describes the UI texture.
// NFRU publishes the rotated generated frame and UI from the render-thread
// OnBackBufferReadyToPresent callback, before this frame's present is queued.
NGLAYER_RUNTIME_EXPORT void NGLayer_SetFrameGenerationEnabled(bool enabled)
{
    if (const auto* api = TryRuntime())
        api->configureFrameGeneration(enabled);
}

NGLAYER_RUNTIME_EXPORT void NGLayer_SetQueueRoleIndices(uint32_t gameQueueFamily,
                                                        uint32_t gameQueueIndex,
                                                        uint32_t presentQueueFamily,
                                                        uint32_t presentQueueIndex)
{
    g_queueRoleIndices.gameQueueFamily.store(gameQueueFamily, std::memory_order_release);
    g_queueRoleIndices.gameQueueIndex.store(gameQueueIndex, std::memory_order_release);
    g_queueRoleIndices.presentQueueFamily.store(presentQueueFamily, std::memory_order_release);
    g_queueRoleIndices.presentQueueIndex.store(presentQueueIndex, std::memory_order_release);
    g_queueRoleIndices.enabled.store(true, std::memory_order_release);

    LAYER_LOGI(
        "SetQueueRoleIndices: game=(family %u idx %u) present=(family %u idx %u)", gameQueueFamily, gameQueueIndex, presentQueueFamily, presentQueueIndex);
}

NGLAYER_RUNTIME_EXPORT FfxErrorCode NGLayer_GetDirectInterpolationOutputV2(uint32_t expectedWidth, uint32_t expectedHeight, FfxResource* output)
{
    if (const auto* api = TryRuntime())
        return api->directOutput(expectedWidth, expectedHeight, output);
    if (output)
        *output = {};
    return FFX_ERROR_INVALID_VERSION;
}

NGLAYER_RUNTIME_EXPORT FfxErrorCode NGLayer_GetDirectInterpolationOutput(FfxResource* output)
{
    // Zero dimensions cancel a pending request without querying the GPU or arming
    // a new one. Preserve the original one-pointer ABI, but require local output.
    return NGLayer_GetDirectInterpolationOutputV2(0, 0, output);
}

NGLAYER_RUNTIME_EXPORT void NGLayer_SetOnlyPresentInterpolated(bool enabled)
{
    if (const auto* api = TryRuntime())
        api->configureOnlyInterpolated(enabled);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_CreateSwapchainKHR(VkDevice                        device,
                                                               const VkSwapchainCreateInfoKHR* pCreateInfo,
                                                               const VkAllocationCallbacks*    pAllocator,
                                                               VkSwapchainKHR*                 pSwapchain)
{
    bool pacingEnabled = false;
    auto next          = LookupDeviceProc(device, &VkLayerDispatchTable::CreateSwapchainKHR, &pacingEnabled);
    if (!pacingEnabled)
    {
        return next ? next(device, pCreateInfo, pAllocator, pSwapchain) : VK_ERROR_INITIALIZATION_FAILED;
    }
    NGFiSwapchainCreate dispatch{};
    {
        ScopedLock lock(g_Lock);
        auto       it = g_deviceDispatchTable.find(GetKey(device));
        if (it == g_deviceDispatchTable.end())
            return VK_ERROR_INITIALIZATION_FAILED;
        dispatch.create = it->second.CreateSwapchainKHR;
        dispatch.queues = g_deviceQueues;
        if (dispatch.queues.vkPhysicalDevice != VK_NULL_HANDLE)
        {
            auto instance = g_instanceDispatchTable.find(GetKey(dispatch.queues.vkPhysicalDevice));
            if (instance != g_instanceDispatchTable.end())
                dispatch.surfaceCapabilities = instance->second.GetPhysicalDeviceSurfaceCapabilitiesKHR;
        }
    }
#if defined(__ANDROID__)
    dispatch.nativeWindow = g_nativeWindow;
#endif
    return Runtime().createSwapchain(device, pCreateInfo, pAllocator, pSwapchain, &dispatch);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
{
    bool pacingEnabled = false;
    auto fn            = LookupDeviceProc(queue, &VkLayerDispatchTable::QueuePresentKHR, &pacingEnabled);
    if (!pacingEnabled)
        return fn ? fn(queue, pPresentInfo) : VK_ERROR_INITIALIZATION_FAILED;
    return Runtime().present(queue, pPresentInfo, fn);
}

VK_LAYER_EXPORT void VKAPI_CALL NGLayer_DestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator)
{
    bool pacingEnabled = false;
    auto fn            = LookupDeviceProc(device, &VkLayerDispatchTable::DestroySwapchainKHR, &pacingEnabled);
    if (pacingEnabled)
        Runtime().destroySwapchain(device, swapchain, pAllocator, fn);
    else if (fn)
        fn(device, swapchain, pAllocator);
}

VK_LAYER_EXPORT void VKAPI_CALL NGLayer_GetDeviceQueue(VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, VkQueue* pQueue)
{
    bool pacingEnabled  = false;
    auto getDeviceQueue = LookupDeviceProc(device, &VkLayerDispatchTable::GetDeviceQueue, &pacingEnabled);
    if (getDeviceQueue)
        getDeviceQueue(device, queueFamilyIndex, queueIndex, pQueue);

    if (!pacingEnabled)
        return;
    // Cache queue role selection for FI setup in CreateSwapchainKHR.
    // Role matching uses explicit indices when provided via NGLayer_SetQueueRoleIndices;
    // otherwise it falls back to the legacy 0/0 (game) and 0/1 (present) defaults.
    if (pQueue && *pQueue != VK_NULL_HANDLE)
    {
        bool roleConfigured = false;
        bool isGameQueue    = false;
        bool isPresentQueue = false;
        roleConfigured      = GetQueueRoleMatch(queueFamilyIndex, queueIndex, isGameQueue, isPresentQueue);

        ScopedLock l(g_Lock);
        auto       it = g_physicalDeviceMap.find(GetKey(device));
        if (it != g_physicalDeviceMap.end() && g_deviceQueues.vkPhysicalDevice == VK_NULL_HANDLE)
            g_deviceQueues.vkPhysicalDevice = it->second;

        if (isGameQueue)
        {
            bool canAssign = g_deviceQueues.vkGameQueue == VK_NULL_HANDLE;
            if (!canAssign && roleConfigured && g_queueCaptureState.gameSource == QueueHandleSource::Fallback &&
                (g_deviceQueues.vkDevice == VK_NULL_HANDLE || g_deviceQueues.vkDevice == device))
            {
                canAssign = true;
                LAYER_LOGI("GetDeviceQueue: overriding cached gameQ with explicit-role match (family %u idx %u)", queueFamilyIndex, queueIndex);
            }
            if (!canAssign && roleConfigured && g_queueCaptureState.gameSource == QueueHandleSource::HookedGetDeviceQueue &&
                g_deviceQueues.vkGameQueue != *pQueue)
            {
                LAYER_LOGI("GetDeviceQueue: keeping first explicit-role gameQ=%p; ignore different handle=%p (family %u idx %u)",
                           static_cast<const void*>(g_deviceQueues.vkGameQueue),
                           static_cast<const void*>(*pQueue),
                           queueFamilyIndex,
                           queueIndex);
            }
            if (!canAssign && roleConfigured && g_deviceQueues.vkDevice != VK_NULL_HANDLE && g_deviceQueues.vkDevice != device)
                LAYER_LOGE("GetDeviceQueue: explicit-role gameQ match from device %p ignored (active device is %p)",
                           static_cast<const void*>(device),
                           static_cast<const void*>(g_deviceQueues.vkDevice));

            if (canAssign)
            {
                g_deviceQueues.vkGameQueue       = *pQueue;
                g_deviceQueues.vkGameQueueFamily = queueFamilyIndex;
                g_deviceQueues.vkDevice          = device;
                g_queueCaptureState.gameSource   = QueueHandleSource::HookedGetDeviceQueue;
                LAYER_LOGI("GetDeviceQueue: gameQ=%p (family %u idx %u)%s",
                           static_cast<const void*>(*pQueue),
                           queueFamilyIndex,
                           queueIndex,
                           roleConfigured ? " [explicit role]" : "");
            }
        }
        if (isPresentQueue)
        {
            bool canAssign = g_deviceQueues.vkPresentQueue == VK_NULL_HANDLE;
            if (!canAssign && roleConfigured && g_queueCaptureState.presentSource == QueueHandleSource::Fallback &&
                (g_deviceQueues.vkDevice == VK_NULL_HANDLE || g_deviceQueues.vkDevice == device))
            {
                canAssign = true;
                LAYER_LOGI("GetDeviceQueue: overriding cached presentQ with explicit-role match (family %u idx %u)", queueFamilyIndex, queueIndex);
            }
            if (!canAssign && roleConfigured && g_queueCaptureState.presentSource == QueueHandleSource::HookedGetDeviceQueue &&
                g_deviceQueues.vkPresentQueue != *pQueue)
            {
                LAYER_LOGI("GetDeviceQueue: keeping first explicit-role presentQ=%p; ignore different handle=%p (family %u idx %u)",
                           static_cast<const void*>(g_deviceQueues.vkPresentQueue),
                           static_cast<const void*>(*pQueue),
                           queueFamilyIndex,
                           queueIndex);
            }
            if (!canAssign && roleConfigured && g_deviceQueues.vkDevice != VK_NULL_HANDLE && g_deviceQueues.vkDevice != device)
                LAYER_LOGE("GetDeviceQueue: explicit-role presentQ match from device %p ignored (active device is %p)",
                           static_cast<const void*>(device),
                           static_cast<const void*>(g_deviceQueues.vkDevice));

            if (canAssign)
            {
                g_deviceQueues.vkPresentQueue       = *pQueue;
                g_deviceQueues.vkPresentQueueFamily = queueFamilyIndex;
                g_deviceQueues.vkDevice             = device;
                g_queueCaptureState.presentSource   = QueueHandleSource::HookedGetDeviceQueue;
                LAYER_LOGI("GetDeviceQueue: presentQ=%p (family %u idx %u)%s",
                           static_cast<const void*>(*pQueue),
                           queueFamilyIndex,
                           queueIndex,
                           roleConfigured ? " [explicit role]" : " — FI dedicated queue");
            }
        }
    }
}
#endif

#define GETPROCADDR(func)           \
    if (!strcmp(pName, "vk" #func)) \
        return (PFN_vkVoidFunction)&NGLayer_##func;
#define GETPROCADDR_INSTANCE(func)                  \
    if (!strcmp(pName, "vk" #func))                 \
    {                                               \
        return (PFN_vkVoidFunction)&NGLayer_##func; \
    }

#if NGLAYER_USE_FRAME_INTERPOLATION
VK_LAYER_EXPORT VkResult VKAPI_CALL
NGLayer_AcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* pImageIndex)
{
    bool pacingEnabled = false;
    auto fn            = LookupDeviceProc(device, &VkLayerDispatchTable::AcquireNextImageKHR, &pacingEnabled);
    if (!pacingEnabled)
        return fn ? fn(device, swapchain, timeout, semaphore, fence, pImageIndex) : VK_ERROR_INITIALIZATION_FAILED;
    return Runtime().acquireNextImage(device, swapchain, timeout, semaphore, fence, pImageIndex, fn);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_AcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR* pAcquireInfo, uint32_t* pImageIndex)
{
    bool pacingEnabled = false;
    auto fn            = LookupDeviceProc(device, &VkLayerDispatchTable::AcquireNextImage2KHR, &pacingEnabled);
    if (!pacingEnabled)
        return fn ? fn(device, pAcquireInfo, pImageIndex) : VK_ERROR_EXTENSION_NOT_PRESENT;
    return Runtime().acquireNextImage2(device, pAcquireInfo, pImageIndex, fn);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_GetSwapchainImagesKHR(VkDevice       device,
                                                                  VkSwapchainKHR swapchain,
                                                                  uint32_t*      pSwapchainImageCount,
                                                                  VkImage*       pSwapchainImages)
{
    bool pacingEnabled = false;
    auto fn            = LookupDeviceProc(device, &VkLayerDispatchTable::GetSwapchainImagesKHR, &pacingEnabled);
    if (!pacingEnabled)
        return fn ? fn(device, swapchain, pSwapchainImageCount, pSwapchainImages) : VK_ERROR_INITIALIZATION_FAILED;
    return Runtime().getImages(device, swapchain, pSwapchainImageCount, pSwapchainImages, fn);
}

VK_LAYER_EXPORT void VKAPI_CALL NGLayer_SetHdrMetadataEXT(VkDevice                device,
                                                          uint32_t                swapchainCount,
                                                          const VkSwapchainKHR*   pSwapchains,
                                                          const VkHdrMetadataEXT* pMetadata)
{
    bool pacingEnabled = false;
    auto fn            = LookupDeviceProc(device, &VkLayerDispatchTable::SetHdrMetadataEXT, &pacingEnabled);
    if (pacingEnabled)
        Runtime().setHdrMetadata(device, swapchainCount, pSwapchains, pMetadata, fn);
    else if (fn)
        fn(device, swapchainCount, pSwapchains, pMetadata);
}

// VK_GOOGLE_display_timing intercepts:
// FI handles are SDK objects, not driver swapchains. Handle their queries here;
// queries for native swapchains continue to the next layer.
VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_GetPastPresentationTimingGOOGLE(VkDevice                        device,
                                                                            VkSwapchainKHR                  swapchain,
                                                                            uint32_t*                       pPresentationTimingCount,
                                                                            VkPastPresentationTimingGOOGLE* pPresentationTimings)
{
    bool pacingEnabled = false;
    auto fn            = LookupDeviceProc(device, &VkLayerDispatchTable::GetPastPresentationTimingGOOGLE, &pacingEnabled);
    if (!pacingEnabled)
        return fn ? fn(device, swapchain, pPresentationTimingCount, pPresentationTimings) : VK_ERROR_EXTENSION_NOT_PRESENT;
    return Runtime().pastTiming(device, swapchain, pPresentationTimingCount, pPresentationTimings, fn);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_GetRefreshCycleDurationGOOGLE(VkDevice                      device,
                                                                          VkSwapchainKHR                swapchain,
                                                                          VkRefreshCycleDurationGOOGLE* pDisplayTimingProperties)
{
    bool pacingEnabled = false;
    auto fn            = LookupDeviceProc(device, &VkLayerDispatchTable::GetRefreshCycleDurationGOOGLE, &pacingEnabled);
    if (!pacingEnabled)
        return fn ? fn(device, swapchain, pDisplayTimingProperties) : VK_ERROR_EXTENSION_NOT_PRESENT;
    return Runtime().refreshCycle(device, swapchain, pDisplayTimingProperties, fn);
}

struct ApplicationQueueLock
{
    ApplicationQueueLock(VkQueue queue, bool enabled)
        : Queue(queue)
        , Enabled(enabled)
    {
        if (Enabled)
            Runtime().lockQueue(queue);
    }
    ~ApplicationQueueLock()
    {
        if (Enabled)
            Runtime().unlockQueue(Queue);
    }
    ApplicationQueueLock(const ApplicationQueueLock&) = delete;
    ApplicationQueueLock& operator=(const ApplicationQueueLock&) = delete;
    VkQueue               Queue;
    bool                  Enabled;
};

VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_QueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence)
{
    bool pacingEnabled = false;
    auto next          = LookupDeviceProc(queue, &VkLayerDispatchTable::QueueSubmit, &pacingEnabled);
    if (!next)
        return VK_ERROR_INITIALIZATION_FAILED;
    // Unreal's submission thread and FI's RHI/presenter threads share queues.
    // The application's submissions must participate in the SDK's lock too.
    ApplicationQueueLock lock(queue, pacingEnabled);
    return next(queue, count, submits, fence);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_QueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence)
{
    bool pacingEnabled = false;
    auto next          = LookupDeviceProc(queue, &VkLayerDispatchTable::QueueSubmit2, &pacingEnabled);
    if (!next)
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    ApplicationQueueLock lock(queue, pacingEnabled);
    return next(queue, count, submits, fence);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_QueueSubmit2KHR(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence)
{
    bool pacingEnabled = false;
    auto next          = LookupDeviceProc(queue, &VkLayerDispatchTable::QueueSubmit2KHR, &pacingEnabled);
    if (!next)
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    ApplicationQueueLock lock(queue, pacingEnabled);
    return next(queue, count, submits, fence);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_QueueBindSparse(VkQueue queue, uint32_t bindInfoCount, const VkBindSparseInfo* pBindInfo, VkFence fence)
{
    bool pacingEnabled = false;
    auto next          = LookupDeviceProc(queue, &VkLayerDispatchTable::QueueBindSparse, &pacingEnabled);
    if (!next)
        return VK_ERROR_DEVICE_LOST;
    ApplicationQueueLock lock(queue, pacingEnabled);
    return next(queue, bindInfoCount, pBindInfo, fence);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_QueueWaitIdle(VkQueue queue)
{
    bool pacingEnabled = false;
    auto next          = LookupDeviceProc(queue, &VkLayerDispatchTable::QueueWaitIdle, &pacingEnabled);
    if (!next)
        return VK_ERROR_INITIALIZATION_FAILED;
    ApplicationQueueLock lock(queue, pacingEnabled);
    return next(queue);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL NGLayer_DeviceWaitIdle(VkDevice device)
{
    bool pacingEnabled = false;
    auto next          = LookupDeviceProc(device, &VkLayerDispatchTable::DeviceWaitIdle, &pacingEnabled);
    if (!pacingEnabled)
        return next ? next(device) : VK_ERROR_INITIALIZATION_FAILED;
    return Runtime().waitDeviceIdle(device, next);
}
#endif

VK_LAYER_EXPORT PFN_vkVoidFunction VKAPI_CALL NGLayer_GetDeviceProcAddr(VkDevice device, const char* pName)
{
    if (!pName)
        return nullptr;

    GETPROCADDR(GetDeviceProcAddr);
    GETPROCADDR(EnumerateDeviceLayerProperties);
    GETPROCADDR(EnumerateDeviceExtensionProperties);
    GETPROCADDR(CreateDevice);
    GETPROCADDR(DestroyDevice);

    if (device == VK_NULL_HANDLE)
    {
        LAYER_LOGE("GetDeviceProcAddr called with VK_NULL_HANDLE device");
        return nullptr;
    }

    PFN_vkGetDeviceProcAddr getDeviceProcAddr = nullptr;
#if NGLAYER_USE_FRAME_INTERPOLATION
    bool pacingEnabled = false;
#endif
    {
        ScopedLock l(g_Lock);
        auto       it = g_deviceDispatchTable.find(GetKey(device));
        if (it == g_deviceDispatchTable.end() || !it->second.GetDeviceProcAddr)
            return nullptr;
        getDeviceProcAddr = it->second.GetDeviceProcAddr;
#if NGLAYER_USE_FRAME_INTERPOLATION
        pacingEnabled = it->second.PacingEnabled;
#endif
    }
    const auto downstream = getDeviceProcAddr(device, pName);
    if (!downstream)
        return nullptr;

#if NGLAYER_USE_FRAME_INTERPOLATION
    if (!pacingEnabled)
        return downstream;

    GETPROCADDR(GetDeviceQueue);
    GETPROCADDR(QueueSubmit);
    GETPROCADDR(QueueBindSparse);
    GETPROCADDR(QueueWaitIdle);
    GETPROCADDR(DeviceWaitIdle);
    GETPROCADDR(CreateSwapchainKHR);
    GETPROCADDR(DestroySwapchainKHR);
    GETPROCADDR(QueuePresentKHR);
    GETPROCADDR(AcquireNextImageKHR);
    GETPROCADDR(AcquireNextImage2KHR);
    GETPROCADDR(GetSwapchainImagesKHR);
    GETPROCADDR(SetHdrMetadataEXT);
    GETPROCADDR(GetPastPresentationTimingGOOGLE);
    GETPROCADDR(GetRefreshCycleDurationGOOGLE);
    return NGLayerWrapOptionalSubmit2(
        pName, downstream, reinterpret_cast<PFN_vkVoidFunction>(NGLayer_QueueSubmit2), reinterpret_cast<PFN_vkVoidFunction>(NGLayer_QueueSubmit2KHR));
#else
    return downstream;
#endif
}

VK_LAYER_EXPORT PFN_vkVoidFunction VKAPI_CALL NGLayer_GetInstanceProcAddr(VkInstance instance, const char* pName)
{
    if (!pName)
        return nullptr;

    // instance chain functions we intercept
    GETPROCADDR_INSTANCE(GetInstanceProcAddr);
    GETPROCADDR_INSTANCE(EnumerateInstanceLayerProperties);
    GETPROCADDR_INSTANCE(EnumerateInstanceExtensionProperties);
    GETPROCADDR_INSTANCE(CreateInstance);
    GETPROCADDR_INSTANCE(DestroyInstance);

    // device chain functions we intercept
    GETPROCADDR_INSTANCE(GetDeviceProcAddr);
    GETPROCADDR_INSTANCE(EnumerateDeviceLayerProperties);
    GETPROCADDR_INSTANCE(EnumerateDeviceExtensionProperties);
    GETPROCADDR_INSTANCE(CreateDevice);
    GETPROCADDR_INSTANCE(DestroyDevice);
#if NGLAYER_USE_FRAME_INTERPOLATION
    GETPROCADDR_INSTANCE(GetDeviceQueue);
    GETPROCADDR_INSTANCE(CreateSwapchainKHR);
    GETPROCADDR_INSTANCE(DestroySwapchainKHR);
    GETPROCADDR_INSTANCE(QueuePresentKHR);
    GETPROCADDR_INSTANCE(QueueSubmit);
    GETPROCADDR_INSTANCE(QueueBindSparse);
    GETPROCADDR_INSTANCE(QueueWaitIdle);
    GETPROCADDR_INSTANCE(DeviceWaitIdle);
    GETPROCADDR_INSTANCE(AcquireNextImageKHR);
    GETPROCADDR_INSTANCE(GetSwapchainImagesKHR);
#endif

    // When instance == VK_NULL_HANDLE, keep intercepted extension wrappers resolvable for
    // instance-less layer introspection and unit tests while returning nullptr for unowned symbols.
    if (instance == VK_NULL_HANDLE)
    {
#if NGLAYER_USE_FRAME_INTERPOLATION
        GETPROCADDR_INSTANCE(AcquireNextImage2KHR);
        GETPROCADDR_INSTANCE(SetHdrMetadataEXT);
        GETPROCADDR_INSTANCE(GetPastPresentationTimingGOOGLE);
        GETPROCADDR_INSTANCE(GetRefreshCycleDurationGOOGLE);
#endif
#if defined(__ANDROID__)
        GETPROCADDR_INSTANCE(CreateAndroidSurfaceKHR);
#endif
        return nullptr;
    }

    PFN_vkGetInstanceProcAddr getInstanceProcAddr = nullptr;
    {
        ScopedLock l(g_Lock);
        auto       it = g_instanceDispatchTable.find(GetKey(instance));
        if (it == g_instanceDispatchTable.end() || !it->second.GetInstanceProcAddr)
            return nullptr;
        getInstanceProcAddr = it->second.GetInstanceProcAddr;
    }
    const auto downstream = getInstanceProcAddr(instance, pName);
    if (!downstream)
        return nullptr;
#if defined(__ANDROID__)
    GETPROCADDR_INSTANCE(CreateAndroidSurfaceKHR);
#endif
#if NGLAYER_USE_FRAME_INTERPOLATION
    GETPROCADDR_INSTANCE(AcquireNextImage2KHR);
    GETPROCADDR_INSTANCE(SetHdrMetadataEXT);
    GETPROCADDR_INSTANCE(GetPastPresentationTimingGOOGLE);
    GETPROCADDR_INSTANCE(GetRefreshCycleDurationGOOGLE);
    // Vulkan proc-addr queries return type-erased PFN_vkVoidFunction pointers.
    return NGLayerWrapOptionalSubmit2(
        pName, downstream, reinterpret_cast<PFN_vkVoidFunction>(NGLayer_QueueSubmit2), reinterpret_cast<PFN_vkVoidFunction>(NGLayer_QueueSubmit2KHR));
#else
    return downstream;
#endif
}

// Standard loader-visible aliases for Android/desktop loaders that resolve
// layer entrypoints by canonical Vulkan symbol names.
VK_LAYER_EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* pName)
{
    return NGLayer_GetInstanceProcAddr(instance, pName);
}

VK_LAYER_EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* pName)
{
    return NGLayer_GetDeviceProcAddr(device, pName);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(uint32_t* pPropertyCount, VkLayerProperties* pProperties)
{
    return NGLayer_EnumerateInstanceLayerProperties(pPropertyCount, pProperties);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL vkEnumerateDeviceLayerProperties(VkPhysicalDevice physicalDevice, uint32_t* pPropertyCount, VkLayerProperties* pProperties)
{
    return NGLayer_EnumerateDeviceLayerProperties(physicalDevice, pPropertyCount, pProperties);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(const char* pLayerName, uint32_t* pPropertyCount, VkExtensionProperties* pProperties)
{
    return NGLayer_EnumerateInstanceExtensionProperties(pLayerName, pPropertyCount, pProperties);
}

VK_LAYER_EXPORT VkResult VKAPI_CALL vkEnumerateDeviceExtensionProperties(VkPhysicalDevice       physicalDevice,
                                                                         const char*            pLayerName,
                                                                         uint32_t*              pPropertyCount,
                                                                         VkExtensionProperties* pProperties)
{
    return NGLayer_EnumerateDeviceExtensionProperties(physicalDevice, pLayerName, pPropertyCount, pProperties);
}

// On Windows/MSVC, vk_layer.h already declares vkNegotiateLoaderLayerInterfaceVersion
// inside an extern "C" block without __declspec(dllexport). Repeating extern "C"
// with __declspec(dllexport) in the definition (via VK_LAYER_EXPORT) causes
// C2375 "redefinition; different linkage". Export the C-linkage symbol via a
// linker pragma instead; on non-Windows platforms use the normal VK_LAYER_EXPORT.
#if defined(_WIN32)
#pragma comment(linker, "/EXPORT:vkNegotiateLoaderLayerInterfaceVersion")
VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* pVersionStruct)
#else
VK_LAYER_EXPORT VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* pVersionStruct)
#endif
{
    if (pVersionStruct == nullptr)
    {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    if (pVersionStruct->loaderLayerInterfaceVersion < 2)
    {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    if (pVersionStruct->loaderLayerInterfaceVersion > 2)
    {
        pVersionStruct->loaderLayerInterfaceVersion = 2;
    }

    pVersionStruct->pfnGetInstanceProcAddr       = NGLayer_GetInstanceProcAddr;
    pVersionStruct->pfnGetDeviceProcAddr         = NGLayer_GetDeviceProcAddr;
    pVersionStruct->pfnGetPhysicalDeviceProcAddr = nullptr;

    LAYER_LOGI("Negotiated loader-layer interface version=%u", pVersionStruct->loaderLayerInterfaceVersion);
    return VK_SUCCESS;
}
