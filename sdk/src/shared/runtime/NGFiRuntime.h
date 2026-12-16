/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <FidelityFX/host/backends/vk/ffx_vk.h>

enum NGFiRecreationState : int32_t
{
    NGFiRecreationStateUnavailable = -1,
    NGFiRecreationStateInactive    = 0,
    NGFiRecreationStateActive      = 1,
};

enum NGFiInputFlags : uint32_t
{
    NGFiInputGenerated            = 1u << 0,
    NGFiInputUi                   = 1u << 1,
    NGFiInputRealFrameUi          = 1u << 2,
    NGFiInputUiPremul             = 1u << 3,
    NGFiInputGeneratedTransferSrc = 1u << 4,
};

struct NGFiLayerInput
{
    uint32_t flags;
    uint32_t realFrameHasUi;
    VkImage  generatedImage;
    VkImage  uiImage;
    VkFormat uiFormat;
    uint32_t width;
    uint32_t height;
};

struct NGFiLayerStatus
{
    uint64_t swapchainId;
    uint64_t physicalPresentCount;
    uint64_t lastPhysicalPresentNs;
    int32_t  recreationState;
    uint32_t frameGenerationEnabled;
    uint32_t hasExtendedState;
};

inline constexpr bool NGFiIsSupportedUiFormat(VkFormat format) noexcept
{
    switch (format)
    {
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        return true;
    default:
        return false;
    }
}

struct NGFiDeviceQueues
{
    VkDevice         vkDevice;
    VkPhysicalDevice vkPhysicalDevice;
    VkQueue          vkGameQueue;
    uint32_t         vkGameQueueFamily;
    VkQueue          vkPresentQueue;
    uint32_t         vkPresentQueueFamily;
};

struct NGFiSwapchainCreate
{
    NGFiDeviceQueues                              queues;
    PFN_vkCreateSwapchainKHR                      create;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR surfaceCapabilities;
    void*                                         nativeWindow;
};

// Private SDK/Layer ABI. The SDK owns FI, publication, operation leases and
// retirement. Calls copy metadata synchronously; Vulkan arrays/callbacks are
// borrowed for the call. Downstream functions must bypass this Layer. Lifecycle
// and application configuration remain externally serialized. Never hold a
// Vulkan queue lock across retirement. getState is a legacy compatibility probe,
// not the interface used by Layer hooks. Both modules must remain loaded.
struct NGFiRuntimeApi
{
    uint64_t version;
    uint64_t size;
    void* (*getState)(uint64_t layout, uint64_t size);
    uint32_t (*initialize)(const VkDeviceContext* device);
    void (*shutdownDevice)(VkDevice device);
    VkResult (*createSwapchain)(VkDevice                        device,
                                const VkSwapchainCreateInfoKHR* info,
                                const VkAllocationCallbacks*    allocator,
                                VkSwapchainKHR*                 swapchain,
                                const NGFiSwapchainCreate*      dispatch);
    void (*destroySwapchain)(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* allocator, PFN_vkDestroySwapchainKHR next);
    VkResult (*getImages)(VkDevice device, VkSwapchainKHR swapchain, uint32_t* count, VkImage* images, PFN_vkGetSwapchainImagesKHR next);
    VkResult (*acquireNextImage)(
        VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index, PFN_vkAcquireNextImageKHR next);
    VkResult (*acquireNextImage2)(VkDevice device, const VkAcquireNextImageInfoKHR* info, uint32_t* index, PFN_vkAcquireNextImage2KHR next);
    VkResult (*present)(VkQueue queue, const VkPresentInfoKHR* info, PFN_vkQueuePresentKHR next);
    void (*setHdrMetadata)(VkDevice device, uint32_t count, const VkSwapchainKHR* swapchains, const VkHdrMetadataEXT* metadata, PFN_vkSetHdrMetadataEXT next);
    VkResult (*pastTiming)(
        VkDevice device, VkSwapchainKHR swapchain, uint32_t* count, VkPastPresentationTimingGOOGLE* timings, PFN_vkGetPastPresentationTimingGOOGLE next);
    VkResult (*refreshCycle)(VkDevice device, VkSwapchainKHR swapchain, VkRefreshCycleDurationGOOGLE* duration, PFN_vkGetRefreshCycleDurationGOOGLE next);
    FfxErrorCode (*configureFrameGeneration)(uint32_t enabled);
    void (*configureOnlyInterpolated)(uint32_t enabled);
    FfxErrorCode (*directOutput)(uint32_t width, uint32_t height, FfxResource* output);
    FfxErrorCode (*publishInput)(const NGFiLayerInput* input);
    FfxErrorCode (*setPacingMode)(uint32_t mode);
    FfxErrorCode (*setTargetHz)(uint32_t hz);
    void (*getStatus)(NGFiLayerStatus* status);
    void (*lockQueue)(VkQueue queue);
    void (*unlockQueue)(VkQueue queue);
    void (*recordPhysicalPresent)();
    void (*setLogLevel)(int level);
    void (*setLogTimestamps)(uint32_t enabled);
    VkResult (*waitDeviceIdle)(VkDevice device, PFN_vkDeviceWaitIdle next);
};

inline constexpr uint64_t NGFiRuntimeVersion = 4;
static_assert(sizeof(void*) == 8, "The private FI runtime ABI supports the existing 64-bit targets.");
static_assert(offsetof(NGFiRuntimeApi, getState) == 16);
static_assert(sizeof(NGFiRuntimeApi) == 16 + 25 * sizeof(void*));
static_assert(sizeof(NGFiDeviceQueues) == 48);
static_assert(sizeof(NGFiSwapchainCreate) == 72);

// Backend-owned FI runtime entry point used by the SDK Layer provider.
#if defined(NGFI_BACKEND_SHARED)
#if defined(_WIN32)
#if defined(NGFI_BACKEND_EXPORTS)
#define NGFI_BACKEND_API __declspec(dllexport)
#else
#define NGFI_BACKEND_API __declspec(dllimport)
#endif
#else
#define NGFI_BACKEND_API __attribute__((visibility("default")))
#endif
#elif defined(_WIN32)
#define NGFI_BACKEND_API
#else
#define NGFI_BACKEND_API __attribute__((visibility("hidden")))
#endif
extern "C" NGFI_BACKEND_API const NGFiRuntimeApi* ffxGetFiRuntimeApiVK(uint64_t version, uint64_t size);

// The linked SDK module must remain loaded for the entire Layer/device lifetime.
// A mismatched version or table size returns null without touching runtime state.
#if defined(_WIN32)
#if defined(NGFI_RUNTIME_EXPORTS)
#define NGFI_API __declspec(dllexport)
#else
#define NGFI_API __declspec(dllimport)
#endif
#else
#define NGFI_API __attribute__((visibility("default")))
#endif
extern "C" NGFI_API const NGFiRuntimeApi* NGFiGetRuntimeApi(uint64_t version, uint64_t size);
