/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "../framework/test_framework.h"
#include "backends/vk/FrameInterpolationSwapchain/FramePacingPolicy.h"

UNIT_TEST_CASE(layer, feedback_phase_follows_one_or_two_refresh_slots)
{
    constexpr uint64_t refresh = 8283135;
    UNIT_TEST_CHECK(FramePacing::phaseFollowingInterval(121, refresh) == refresh);
    UNIT_TEST_CHECK(FramePacing::phaseFollowingInterval(60, refresh) == 2 * refresh);
    UNIT_TEST_CHECK(FramePacing::phaseFollowingInterval(90, refresh) == 0);
    UNIT_TEST_CHECK(FramePacing::phaseFollowingInterval(40, refresh) == 0);
    UNIT_TEST_CHECK(FramePacing::phaseFollowingInterval(0, refresh) == 0);
    UNIT_TEST_CHECK(FramePacing::phaseFollowingInterval(60, 0) == 0);
    UNIT_TEST_CHECK(FramePacing::phaseFollowingInterval(60, (std::numeric_limits<uint64_t>::max)()) == 0);

    constexpr uint64_t oneSlotInterval = refresh;
    constexpr uint64_t twoSlotInterval = 2 * refresh;
    constexpr uint64_t jitterNs        = 100000;
    constexpr uint64_t onTimeOffsetNs  = 1000000;
    constexpr uint64_t stallJumpNs     = 500000;

    uint64_t       anchor     = 1000000000;
    uint64_t       ideal      = anchor + twoSlotInterval;
    int64_t        correction = 0;
    const uint64_t adjusted   = FramePacing::followPresentationPhase(anchor, ideal, anchor + jitterNs, refresh, oneSlotInterval, anchor + refresh, correction);
    UNIT_TEST_CHECK(correction == static_cast<int64_t>(jitterNs));
    UNIT_TEST_CHECK(adjusted == 1000100000 && ideal == 1000100000 + twoSlotInterval);

    // 60 Hz @ 120 Hz (interval = 2 * refresh): refresh < now - ideal <= interval is on time, so phaseAnchor and ideal
    // shift together without snapping across a VSync boundary on negative actualPresentTime jitter.
    anchor                        = 1000000000;
    ideal                         = anchor;
    const uint64_t onTimeNow      = ideal + refresh + onTimeOffsetNs;
    uint64_t       plannedTarget  = 0;
    const uint64_t followedAnchor = FramePacing::followPresentationPhase(anchor, ideal, anchor - jitterNs, refresh, twoSlotInterval, onTimeNow, correction);
    FramePacing::advancePresentationDeadline(ideal, onTimeNow, twoSlotInterval, followedAnchor, refresh, refresh, &plannedTarget);
    UNIT_TEST_CHECK(correction == -static_cast<int64_t>(jitterNs));
    UNIT_TEST_CHECK(plannedTarget == followedAnchor + twoSlotInterval);

    // Overdue past ideal + interval enters recovery directly without rate-limited step adjustment.
    const uint64_t overdueNow = ideal + twoSlotInterval + onTimeOffsetNs;
    UNIT_TEST_CHECK(FramePacing::followPresentationPhase(anchor, ideal, followedAnchor + stallJumpNs, refresh, twoSlotInterval, overdueNow, correction) ==
                    followedAnchor + stallJumpNs);
    UNIT_TEST_CHECK(correction == 0);
    return true;
}

UNIT_TEST_CASE(layer, mode2_preserves_cadence_through_small_delays)
{
    constexpr uint64_t interval          = 16000000;
    constexpr uint64_t lead              = 1000000;
    constexpr uint64_t start             = 1000000000;
    uint64_t           ideal             = 0;
    uint64_t           previousPresentNs = start;
    for (uint64_t output = 1; output <= 120; ++output)
    {
        const uint64_t deadline = FramePacing::advanceRelativePresentationDeadline(ideal, previousPresentNs, interval, lead);
        UNIT_TEST_CHECK(deadline == start + output * interval - lead);
        previousPresentNs = deadline + lead + 200000;
    }
    return true;
}

UNIT_TEST_CASE(layer, mode2_rebases_after_stall_and_reset)
{
    constexpr uint64_t interval = 16000000;
    constexpr uint64_t start    = 1000000000;
    uint64_t           ideal    = 0;
    FramePacing::advanceRelativePresentationDeadline(ideal, start, interval, 0);
    const uint64_t late = start + 5 * interval;
    UNIT_TEST_CHECK(FramePacing::advanceRelativePresentationDeadline(ideal, late, interval, 1000000) == late + interval - 1000000);
    const uint64_t next = late + interval;
    UNIT_TEST_CHECK(FramePacing::advanceRelativePresentationDeadline(ideal, next, interval, interval) == next + interval / 2);
    ideal = 0;
    UNIT_TEST_CHECK(FramePacing::advanceRelativePresentationDeadline(ideal, next, interval, 0) == next + interval);
    return true;
}

UNIT_TEST_CASE(layer, vsync_slot_pacing_and_non_divisor_cadence)
{
    constexpr uint64_t anchor   = 1000000000ULL;
    constexpr uint64_t refresh  = 8000000ULL;
    constexpr uint64_t interval = 8000000ULL;
    constexpr uint64_t lead     = 4000000ULL;

    // Initial or reset slot claims the nearest refresh edge after now; if already inside lead, deadline <= now (no sleep).
    uint64_t ideal  = 0;
    uint64_t target = 0;
    uint64_t d1     = FramePacing::advancePresentationDeadline(ideal, anchor + 6000000ULL, interval, anchor, refresh, lead, &target);
    UNIT_TEST_CHECK(target == anchor + refresh && d1 == anchor + refresh - lead && d1 < anchor + 6000000ULL);

    // Next output whose nearest VSync is already occupied advances by one interval instead of colliding.
    uint64_t d2 = FramePacing::advancePresentationDeadline(ideal, anchor + 6500000ULL, interval, anchor, refresh, lead, &target);
    UNIT_TEST_CHECK(target == anchor + 2 * refresh && d2 == anchor + 2 * refresh - lead);

    // After an idle gap past ideal + interval, pacing jumps directly to the nearest refresh edge after now.
    uint64_t d3 = FramePacing::advancePresentationDeadline(ideal, anchor + 5 * refresh, interval, anchor, refresh, lead, &target);
    UNIT_TEST_CHECK(target == anchor + 6 * refresh && d3 == anchor + 6 * refresh - lead);

    // 90 Hz on a 120 Hz display preserves unquantized ideal phase (~40 refresh periods for 30 intervals, not 60 like 60 Hz).
    constexpr uint64_t refresh120 = 8333333ULL;
    constexpr uint64_t interval90 = 11111111ULL;
    constexpr uint64_t lead120    = refresh120 / 2;
    ideal                         = 0;
    FramePacing::advancePresentationDeadline(ideal, anchor + 1000000ULL, interval90, anchor, refresh120, lead120, &target);
    const uint64_t first90 = target;
    for (int i = 0; i < 30; ++i)
        FramePacing::advancePresentationDeadline(ideal, first90 + static_cast<uint64_t>(i) * refresh120, interval90, anchor, refresh120, lead120, &target);
    UNIT_TEST_CHECK(target >= first90 + 40 * refresh120 && target <= first90 + 41 * refresh120);

    // Adaptive pacing (targetHz == 0) divides a 2T source period into 1T per frame when presenting generated + real,
    // and retains the full 2T slot when falling back to presenting only the real frame.
    UNIT_TEST_CHECK(FramePacing::outputInterval(2 * refresh, 2, 0, refresh) == refresh);
    UNIT_TEST_CHECK(FramePacing::outputInterval(2 * refresh, 1, 0, refresh) == 2 * refresh);

    // snapToRefreshGrid handles timestamps before anchor and near-max saturation.
    UNIT_TEST_CHECK(FramePacing::snapToRefreshGrid(anchor - 3000000ULL, anchor, refresh) == anchor);
    constexpr uint64_t maxTime = (std::numeric_limits<uint64_t>::max)();
    UNIT_TEST_CHECK(FramePacing::snapToRefreshGrid(maxTime - 10, anchor, refresh) == maxTime);
    return true;
}

UNIT_TEST_CASE(layer, generated_gpu_completion_reconciles_real_slot)
{
    constexpr uint64_t anchor   = 1000000000ULL;
    constexpr uint64_t refresh  = 8000000ULL;
    constexpr uint64_t interval = 8000000ULL;
    constexpr uint64_t lead     = 4000000ULL;

    uint64_t ideal    = 0;
    uint64_t p1Target = 0;
    uint64_t p2Target = 0;
    FramePacing::advancePresentationDeadline(ideal, anchor + 2000000ULL, interval, anchor, refresh, lead, &p1Target);
    UNIT_TEST_CHECK(p1Target == anchor + refresh);

    // On-time generated GPU completion keeps P1 at anchor + R and places P2 at anchor + 2R.
    FramePacing::reconcileGeneratedPresentSlot(ideal, p1Target, anchor + refresh, anchor, refresh);
    FramePacing::advancePresentationDeadline(ideal, anchor + refresh - 1000000ULL, interval, anchor, refresh, lead, &p2Target);
    UNIT_TEST_CHECK(p2Target == anchor + 2 * refresh);

    // Next pair: generated GPU finishes late at anchor + 4R + 1 ms -> P1 actually lands on anchor + 5R, so P2 moves to anchor + 6R.
    FramePacing::advancePresentationDeadline(ideal, anchor + 2 * refresh + 1000000ULL, interval, anchor, refresh, lead, &p1Target);
    UNIT_TEST_CHECK(p1Target == anchor + 3 * refresh);
    const uint64_t lateDone = anchor + 4 * refresh + 1000000ULL;
    FramePacing::reconcileGeneratedPresentSlot(ideal, p1Target, lateDone, anchor, refresh);
    UNIT_TEST_CHECK(ideal == anchor + 5 * refresh);
    FramePacing::advancePresentationDeadline(ideal, lateDone, interval, anchor, refresh, lead, &p2Target);
    UNIT_TEST_CHECK(p2Target == anchor + 6 * refresh);
    return true;
}

UNIT_TEST_CASE(layer, fractional_fifo_desired_present_time_and_wakeup_margin)
{
    constexpr uint64_t anchor     = 1000000000ULL;
    constexpr uint64_t refresh120 = 8333333ULL;
    constexpr uint64_t refresh60  = 16666667ULL;
    constexpr uint64_t refresh180 = 5555555ULL;
    constexpr uint64_t refresh240 = 4166666ULL;
    constexpr uint64_t interval60 = 16666667ULL;
    constexpr uint64_t interval90 = 11111111ULL;

    // Positive: Mode 1 + FIFO + valid anchor + fractional refresh (30->60 @ 120 Hz, and >5% above refresh).
    UNIT_TEST_CHECK(FramePacing::shouldUseDesiredPresentTime(1, true, anchor, refresh120, interval60));
    UNIT_TEST_CHECK(FramePacing::shouldUseDesiredPresentTime(1, true, anchor, refresh120, refresh120 + (refresh120 / 20) + 1));
    UNIT_TEST_CHECK(FramePacing::desiredPresentTimeForSlot(true, anchor + 2 * refresh120, refresh120) == anchor + 2 * refresh120 - refresh120 / 2);

    // Negative: non-FIFO (MAILBOX/IMMEDIATE), non-Mode 1, missing anchor, 1:1 full refresh, sub-6ms refresh, 5% tolerance edge, or underflow.
    UNIT_TEST_CHECK(!FramePacing::shouldUseDesiredPresentTime(1, false, anchor, refresh120, interval60));
    UNIT_TEST_CHECK(!FramePacing::shouldUseDesiredPresentTime(0, true, anchor, refresh120, interval60));
    UNIT_TEST_CHECK(!FramePacing::shouldUseDesiredPresentTime(2, true, anchor, refresh120, interval60));
    UNIT_TEST_CHECK(!FramePacing::shouldUseDesiredPresentTime(1, true, 0, refresh120, interval60));
    UNIT_TEST_CHECK(!FramePacing::shouldUseDesiredPresentTime(1, true, anchor, refresh120, refresh120));
    UNIT_TEST_CHECK(!FramePacing::shouldUseDesiredPresentTime(1, true, anchor, refresh120, refresh120 + (refresh120 / 20)));
    UNIT_TEST_CHECK(!FramePacing::shouldUseDesiredPresentTime(1, true, anchor, refresh60, refresh60));
    UNIT_TEST_CHECK(!FramePacing::shouldUseDesiredPresentTime(1, true, anchor, refresh180, interval60));
    UNIT_TEST_CHECK(!FramePacing::shouldUseDesiredPresentTime(1, true, anchor, refresh240, interval60));
    UNIT_TEST_CHECK(FramePacing::desiredPresentTimeForSlot(false, anchor + 2 * refresh120, refresh120) == 0);
    UNIT_TEST_CHECK(FramePacing::desiredPresentTimeForSlot(true, refresh120 / 4, refresh120) == 0);

    // Wakeup margin caps at 1 ms for 60-120 Hz and scales proportionally on 180-240 Hz.
    UNIT_TEST_CHECK(FramePacing::semaphoreWakeupMarginNs(refresh60) == 1000000ULL);
    UNIT_TEST_CHECK(FramePacing::semaphoreWakeupMarginNs(refresh120) == 1000000ULL);
    UNIT_TEST_CHECK(FramePacing::semaphoreWakeupMarginNs(refresh180) == refresh180 / 8);
    UNIT_TEST_CHECK(FramePacing::semaphoreWakeupMarginNs(refresh240) == refresh240 / 8);
    UNIT_TEST_CHECK(FramePacing::semaphoreWakeupMarginNs(0) == 1000000ULL);

    // Post-P1 backpressure applies on <=60 Hz output (interval >= 15 ms).
    UNIT_TEST_CHECK(FramePacing::shouldHoldPresentUntilP1(interval60));
    UNIT_TEST_CHECK(FramePacing::shouldHoldPresentUntilP1(15000000ULL));
    UNIT_TEST_CHECK(!FramePacing::shouldHoldPresentUntilP1(14999999ULL));
    UNIT_TEST_CHECK(!FramePacing::shouldHoldPresentUntilP1(interval90));
    UNIT_TEST_CHECK(!FramePacing::shouldHoldPresentUntilP1(refresh120));
    UNIT_TEST_CHECK(!FramePacing::shouldHoldPresentUntilP1(0));
    return true;
}

UNIT_TEST_CASE(layer, timing_history_next_index_and_deadline_bounds)
{
    // 32-bit presentID wrap-around and half-range boundary.
    UNIT_TEST_CHECK(FramePacing::isNewerPresentId(2u, 1u));
    UNIT_TEST_CHECK(!FramePacing::isNewerPresentId(1u, 1u));
    UNIT_TEST_CHECK(!FramePacing::isNewerPresentId(1u, 2u));
    UNIT_TEST_CHECK(FramePacing::isNewerPresentId(1u, 0xFFFFFFFEu));
    UNIT_TEST_CHECK(!FramePacing::isNewerPresentId(0xFFFFFFFEu, 1u));
    UNIT_TEST_CHECK(!FramePacing::isNewerPresentId(0x80000000u, 0u));

    struct MockTiming
    {
        uint32_t presentID;
        uint64_t actualPresentTime;
    };
    const MockTiming timings[] = {
        {0xFFFFFFFEu, 1000ULL},  // consumed
        {0xFFFFFFFFu, 0ULL},     // missing timestamp
        {1u, 1500ULL},           // before epoch
        {3u, 3000ULL},           // same timestamp, newer ID than 2
        {2u, 3000ULL},           // earliest eligible & older ID on tie
        {4u, 2500ULL},           // older than previousTime when previousTime == 2800
    };
    const bool consumed[] = {true, false, false, false, false, false};
    // With previousTime == 0, entry 2 (1500 < epoch 2000) is rejected solely by epoch, selecting entry 5 (2500).
    UNIT_TEST_CHECK(FramePacing::nextTimingIndex(timings, 6, consumed, 1u, 0ULL, 2000ULL) == 5u);
    UNIT_TEST_CHECK(FramePacing::nextTimingIndex(timings, 6, consumed, 1u, 2800ULL, 2000ULL) == 4u);
    const bool allConsumed[] = {true, true, true, true, true, true};
    UNIT_TEST_CHECK(FramePacing::nextTimingIndex(timings, 6, allConsumed, 1u, 2800ULL, 2000ULL) == 6u);

    // TimingHistory ring-buffer tracking, zero-interval invalidation, and slot overwrite.
    FramePacing::TimingHistory<4> history;
    uint64_t                      position = 0;
    UNIT_TEST_CHECK(!history.lookup(1u, position));
    history.record(1u, 8000000ULL);
    UNIT_TEST_CHECK(history.lookup(1u, position) && position == 8000000ULL);
    history.record(2u, 0ULL);
    UNIT_TEST_CHECK(!history.lookup(2u, position));
    history.record(5u, 8000000ULL);
    UNIT_TEST_CHECK(!history.lookup(1u, position));
    UNIT_TEST_CHECK(history.lookup(5u, position) && position == 16000000ULL);

    // presentationDeadline clamps lead to interval / 2, avoids underflow, and saturates near UINT64_MAX.
    UNIT_TEST_CHECK(FramePacing::presentationDeadline(10000000ULL, 16000000ULL, 0ULL, 0ULL, 12000000ULL) == 18000000ULL);
    UNIT_TEST_CHECK(FramePacing::presentationDeadline(1000000ULL, 4000000ULL, 0ULL, 0ULL, 10000000ULL) == 3000000ULL);
    UNIT_TEST_CHECK(FramePacing::presentationDeadline(0ULL, 4000000ULL, 0ULL, 0ULL, 2000000ULL) == 2000000ULL);
    UNIT_TEST_CHECK(FramePacing::presentationDeadline(1000000ULL, 2000000ULL, 0ULL, 0ULL, 1000000ULL) == 2000000ULL);
    UNIT_TEST_CHECK(FramePacing::presentationDeadline(0ULL, 0ULL, 0ULL, 0ULL, 0ULL) == 0ULL);
    constexpr uint64_t maxTime = (std::numeric_limits<uint64_t>::max)();
    UNIT_TEST_CHECK(FramePacing::presentationDeadline(maxTime - 10ULL, 1000ULL, 0ULL, 0ULL, 100ULL) == maxTime - 100ULL);
    return true;
}

#if defined(NGSDK_TEST_LAYER_MODULE) && (defined(_WIN32) || defined(__ANDROID__))
#include "../framework/vk_test_utils.h"
#include "backends/vk/FrameInterpolationSwapchain/FrameInterpolationSwapchainVK.h"
#include "runtime/NGFiRuntime.h"
#include "runtime/NGLayerSharedState.h"
#include <ffx_api/vk/ffx_api_layer.hpp>
#include <vulkan/vk_layer.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace
{
    void* LoadLayerModule()
    {
#if defined(_WIN32)
        static const auto module = LoadLibraryA(NGSDK_TEST_LAYER_MODULE);
#else
        static void* const module = []() -> void* {
            if (void* direct = dlopen(NGSDK_TEST_LAYER_MODULE, RTLD_NOW | RTLD_LOCAL))
                return direct;
            const char* slash = std::strrchr(NGSDK_TEST_LAYER_MODULE, '/');
            return slash ? dlopen(slash + 1, RTLD_NOW | RTLD_LOCAL) : nullptr;
        }();
#endif
        return module;
    }

    template <typename Function>
    Function LayerFunction(const char* name)
    {
#if defined(_WIN32)
        const auto getProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(static_cast<HMODULE>(LoadLayerModule()), "vkGetInstanceProcAddr"));
#else
        const auto getProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(LoadLayerModule(), "vkGetInstanceProcAddr"));
#endif
        return getProc ? reinterpret_cast<Function>(getProc(VK_NULL_HANDLE, name)) : nullptr;
    }

    // Mock only downstream Vulkan to exercise the exported Layer and public FFX API without a GPU.
    struct PacingFixture
    {
        static PacingFixture* current;
        void*                 instanceKey         = this;
        void*                 deviceKey           = &deviceKey;
        VkInstance            instance            = VK_NULL_HANDLE;
        VkDevice              device              = VK_NULL_HANDLE;
        ffxContext            context             = nullptr;
        bool                  armSupported        = false;
        bool                  injected            = false;
        bool                  fiSetupRequested    = false;
        uint32_t              queueRequests       = 0;
        uint32_t              destroyedSwapchains = 0;
        uint32_t              deviceProcLookups   = 0;
        uint32_t              queueSubmits        = 0;
        uint32_t              queueSubmit2s       = 0;
        uint32_t              queueBindSparses    = 0;
        uint32_t              queueWaits          = 0;

        ~PacingFixture()
        {
            if (device)
                LayerFunction<PFN_vkDestroyDevice>("vkDestroyDevice")(device, nullptr);
            if (instance)
                LayerFunction<PFN_vkDestroyInstance>("vkDestroyInstance")(instance, nullptr);
            current = nullptr;
        }

        static VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo*, const VkAllocationCallbacks*, VkInstance* output)
        {
            // Dispatchable test handles expose the loader dispatch key as their first word.
            *output = reinterpret_cast<VkInstance>(&current->instanceKey);
            return VK_SUCCESS;
        }

        static void VKAPI_CALL DestroyInstance(VkInstance, const VkAllocationCallbacks*)
        {
        }
        static void VKAPI_CALL DestroyDevice(VkDevice, const VkAllocationCallbacks*)
        {
        }

        static void VKAPI_CALL Properties(VkPhysicalDevice, VkPhysicalDeviceProperties* properties)
        {
            *properties            = {};
            properties->apiVersion = VK_API_VERSION_1_3;
        }

        static VkResult VKAPI_CALL Extensions(VkPhysicalDevice, const char*, uint32_t* count, VkExtensionProperties* properties)
        {
            const char* names[]   = {VK_ARM_TENSORS_EXTENSION_NAME,
                                   VK_ARM_DATA_GRAPH_EXTENSION_NAME,
                                   VK_KHR_MAINTENANCE_5_EXTENSION_NAME,
                                   VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME};
            const auto  available = current->armSupported ? static_cast<uint32_t>(std::size(names)) : 0u;
            if (properties)
            {
                for (uint32_t i = 0; i < (std::min)(*count, available); ++i)
                    std::strcpy(properties[i].extensionName, names[i]);
            }
            *count = available;
            return VK_SUCCESS;
        }

        static void VKAPI_CALL Features(VkPhysicalDevice, VkPhysicalDeviceFeatures2* features)
        {
            for (auto* node = static_cast<VkBaseOutStructure*>(features->pNext); node; node = node->pNext)
            {
                if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TENSOR_FEATURES_ARM)
                {
                    auto* tensors    = reinterpret_cast<VkPhysicalDeviceTensorFeaturesARM*>(node);
                    tensors->tensors = tensors->shaderTensorAccess = current->armSupported;
                }
                if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DATA_GRAPH_FEATURES_ARM)
                    reinterpret_cast<VkPhysicalDeviceDataGraphFeaturesARM*>(node)->dataGraph = current->armSupported;
            }
        }

        static VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice, const VkDeviceCreateInfo* info, const VkAllocationCallbacks*, VkDevice* output)
        {
            bool tensors = false, graph = false;
            for (uint32_t i = 0; i < info->enabledExtensionCount; ++i)
            {
                tensors |= std::strcmp(info->ppEnabledExtensionNames[i], VK_ARM_TENSORS_EXTENSION_NAME) == 0;
                graph |= std::strcmp(info->ppEnabledExtensionNames[i], VK_ARM_DATA_GRAPH_EXTENSION_NAME) == 0;
            }
            current->injected = tensors && graph;
            *output           = reinterpret_cast<VkDevice>(&current->deviceKey);
            return VK_SUCCESS;
        }

        static void VKAPI_CALL GetQueue(VkDevice, uint32_t, uint32_t, VkQueue* queue)
        {
            ++current->queueRequests;
            *queue = reinterpret_cast<VkQueue>(&current->deviceKey);
        }

        static VkResult VKAPI_CALL CreateSwapchain(VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR* output)
        {
            *output = reinterpret_cast<VkSwapchainKHR>(current);
            return VK_SUCCESS;
        }

        static void VKAPI_CALL DestroySwapchain(VkDevice, VkSwapchainKHR, const VkAllocationCallbacks*)
        {
            ++current->destroyedSwapchains;
        }

        static VkResult VKAPI_CALL Acquire(VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t* index)
        {
            *index = 0;
            return VK_SUBOPTIMAL_KHR;
        }

        static VkResult VKAPI_CALL Present(VkQueue, const VkPresentInfoKHR* info)
        {
            if (info->pResults)
                info->pResults[0] = VK_SUBOPTIMAL_KHR;
            return VK_SUBOPTIMAL_KHR;
        }
        static VkResult VKAPI_CALL Submit(VkQueue, uint32_t, const VkSubmitInfo*, VkFence)
        {
            ++current->queueSubmits;
            return VK_SUCCESS;
        }
        static VkResult VKAPI_CALL Submit2(VkQueue, uint32_t, const VkSubmitInfo2*, VkFence)
        {
            ++current->queueSubmit2s;
            return VK_SUCCESS;
        }
        static VkResult VKAPI_CALL BindSparse(VkQueue, uint32_t, const VkBindSparseInfo*, VkFence)
        {
            ++current->queueBindSparses;
            return VK_SUCCESS;
        }
        static VkResult VKAPI_CALL QueueWait(VkQueue)
        {
            ++current->queueWaits;
            return VK_SUCCESS;
        }
        static VkResult VKAPI_CALL Wait(VkDevice)
        {
            return VK_SUCCESS;
        }

        static PFN_vkVoidFunction VKAPI_CALL DeviceProc(VkDevice, const char* name)
        {
            ++current->deviceProcLookups;
#define MOCK_DEVICE_PROC(symbol, function)    \
    if (std::strcmp(name, "vk" #symbol) == 0) \
    return reinterpret_cast<PFN_vkVoidFunction>(function)
            MOCK_DEVICE_PROC(GetDeviceProcAddr, DeviceProc);
            MOCK_DEVICE_PROC(DestroyDevice, DestroyDevice);
            MOCK_DEVICE_PROC(GetDeviceQueue, GetQueue);
            MOCK_DEVICE_PROC(QueueSubmit, Submit);
            MOCK_DEVICE_PROC(QueueSubmit2, Submit2);
            MOCK_DEVICE_PROC(QueueBindSparse, BindSparse);
            MOCK_DEVICE_PROC(QueueWaitIdle, QueueWait);
            MOCK_DEVICE_PROC(CreateSwapchainKHR, CreateSwapchain);
            MOCK_DEVICE_PROC(DestroySwapchainKHR, DestroySwapchain);
            MOCK_DEVICE_PROC(AcquireNextImageKHR, Acquire);
            MOCK_DEVICE_PROC(QueuePresentKHR, Present);
            MOCK_DEVICE_PROC(DeviceWaitIdle, Wait);
#undef MOCK_DEVICE_PROC
            if (std::strcmp(name, "vkCreateImage") == 0)
                current->fiSetupRequested = true;
            return nullptr;
        }

        static PFN_vkVoidFunction VKAPI_CALL InstanceProc(VkInstance, const char* name)
        {
#define MOCK_INSTANCE_PROC(symbol, function)  \
    if (std::strcmp(name, "vk" #symbol) == 0) \
    return reinterpret_cast<PFN_vkVoidFunction>(function)
            MOCK_INSTANCE_PROC(GetInstanceProcAddr, InstanceProc);
            MOCK_INSTANCE_PROC(CreateInstance, CreateInstance);
            MOCK_INSTANCE_PROC(DestroyInstance, DestroyInstance);
            MOCK_INSTANCE_PROC(CreateDevice, CreateDevice);
            MOCK_INSTANCE_PROC(QueueSubmit, Submit);
            MOCK_INSTANCE_PROC(QueueSubmit2, Submit2);
            MOCK_INSTANCE_PROC(QueueBindSparse, BindSparse);
            MOCK_INSTANCE_PROC(QueueWaitIdle, QueueWait);
            MOCK_INSTANCE_PROC(DeviceWaitIdle, Wait);
            MOCK_INSTANCE_PROC(GetPhysicalDeviceProperties, Properties);
            MOCK_INSTANCE_PROC(GetPhysicalDeviceFeatures2, Features);
            MOCK_INSTANCE_PROC(EnumerateDeviceExtensionProperties, Extensions);
#undef MOCK_INSTANCE_PROC
            return nullptr;
        }

        bool Initialize()
        {
            current = this;
            if (!LoadLayerModule())
                return false;
            ffx::QueryDescLayerContextVK query{};
            query.layerModule = LoadLayerModule();
            query.pOutContext = &context;
            if (ffxQuery(nullptr, &query.header) != FFX_API_RETURN_OK)
                return false;
            VkLayerInstanceLink link{};
            link.pfnNextGetInstanceProcAddr = InstanceProc;
            VkLayerInstanceCreateInfo chain{};
            chain.sType        = VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO;
            chain.function     = VK_LAYER_LINK_INFO;
            chain.u.pLayerInfo = &link;
            VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
            info.pNext = &chain;
            return LayerFunction<PFN_vkCreateInstance>("vkCreateInstance")(&info, nullptr, &instance) == VK_SUCCESS;
        }

        bool Create()
        {
            VkLayerDeviceLink link{};
            link.pfnNextGetInstanceProcAddr = InstanceProc;
            link.pfnNextGetDeviceProcAddr   = DeviceProc;
            VkLayerDeviceCreateInfo chain{};
            chain.sType                      = VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO;
            chain.function                   = VK_LAYER_LINK_INFO;
            chain.u.pLayerInfo               = &link;
            const float             priority = 1.0f;
            VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
            queue.queueCount             = 1;
            queue.pQueuePriorities       = &priority;
            const char*        extension = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
            VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
            info.pNext                   = &chain;
            info.queueCreateInfoCount    = 1;
            info.pQueueCreateInfos       = &queue;
            info.enabledExtensionCount   = 1;
            info.ppEnabledExtensionNames = &extension;
            return LayerFunction<PFN_vkCreateDevice>("vkCreateDevice")(reinterpret_cast<VkPhysicalDevice>(&instanceKey), &info, nullptr, &device) == VK_SUCCESS;
        }
    };

    PacingFixture* PacingFixture::current = nullptr;

    constexpr uint32_t imageSize          = 8;
    constexpr uint32_t imageCount         = 3;
    constexpr VkFormat imageFormat        = VK_FORMAT_R8G8B8A8_UNORM;
    constexpr uint64_t fenceWaitTimeoutNs = 5'000'000'000ULL;

    struct LayerFixture;
    LayerFixture* fixture = nullptr;

    struct LayerFixture
    {
        unit_test::vk::VulkanContext                 vk{};
        unit_test::vk::VulkanContext                 readback{};
        std::array<unit_test::vk::Image, imageCount> outputs{};
        unit_test::vk::Image                         generated{};
        unit_test::vk::Image                         ui{};
        std::array<float, 4>                         generatedColor{0.2f, 0.4f, 0.6f, 1.0f};
        std::array<float, 4>                         backgroundColor{0.2f, 0.4f, 0.6f, 1.0f};
        const NGFiRuntimeApi*                        runtime                   = nullptr;
        ffxContext                                   context                   = nullptr;
        VkSwapchainKHR                               swapchain                 = VK_NULL_HANDLE;
        VkQueue                                      presentQueue              = VK_NULL_HANDLE;
        uint32_t                                     nextImage                 = 0;
        bool                                         skipped                   = false;
        VkResult                                     acquireResult             = VK_SUCCESS;
        VkResult                                     presentResult             = VK_NOT_READY;
        VkResult*                                    presentResults            = nullptr;
        VkResult                                     counterResult             = VK_SUCCESS;
        VkResult                                     surfaceCapabilitiesResult = VK_SUCCESS;
        VkImageUsageFlags                            supportedSurfaceUsageFlags =
            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        bool counterZero = false;
        // Present callbacks run on the presenter thread; guard handoff to Render() with presentMutex/presentCv.
        std::array<uint32_t, imageCount>  presentedImages{};
        size_t                            presentedImageCount        = 0;
        uintptr_t                         createdSwapchainId         = 0x1000;
        uint32_t                          lastCreatedMinImageCount   = 0;
        size_t                            generatedCopyCount         = 0;
        size_t                            realFrameToInterpCopyCount = 0;
        std::mutex                        presentMutex;
        std::condition_variable           presentCv;
        VkImage                           trackedGeneratedImage = VK_NULL_HANDLE;
        std::atomic<uint32_t>             generatedImageBarrierCount{0};
        std::atomic<uint32_t>             generatedImageLayoutTransitionCount{0};
        std::atomic<bool>                 callbackFailed{false};
        std::atomic<bool>                 forbidPresentPoolAllocation{false};
        std::atomic<bool>                 failNextPresentSubmit{false};
        std::atomic<bool>                 failNextProducerCommands{false};
        std::atomic<bool>                 failNextGameSignal{false};
        std::atomic<uint32_t>             failGameCommandlessSubmitOrdinal{0};
        std::atomic<uint32_t>             gameCommandlessSubmitCount{0};
        std::atomic<uint32_t>             presentToGameReacquireBarrierCount{0};
        std::atomic<uint32_t>             physicalAcquireCount{0};
        VkDebugUtilsMessengerEXT          debugMessenger = VK_NULL_HANDLE;
        std::atomic<uint32_t>             validationErrorCount{0};
        std::vector<std::string>          validationErrors;
        std::mutex                        validationMutex;
        std::vector<std::vector<uint8_t>> pixels;
        std::string                       error;

        static VKAPI_ATTR VkBool32 VKAPI_CALL DebugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT      severity,
                                                            VkDebugUtilsMessageTypeFlagsEXT             type,
                                                            const VkDebugUtilsMessengerCallbackDataEXT* data,
                                                            void*                                       userData)
        {
            (void)type;
            if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) && userData && data && data->pMessage)
            {
                auto* self = static_cast<LayerFixture*>(userData);
                self->validationErrorCount.fetch_add(1u, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lock(self->validationMutex);
                if (self->validationErrors.size() < 16)
                    self->validationErrors.emplace_back(data->pMessage);
                std::fprintf(stderr, "[VulkanValidationError] %s\n", data->pMessage);
            }
            return VK_FALSE;
        }

        ~LayerFixture()
        {
            if (runtime && vk.device)
                runtime->shutdownDevice(vk.device);
            if (vk.device)
            {
                vkDeviceWaitIdle(vk.device);
                for (auto& image : outputs)
                    unit_test::vk::DestroyImage(vk, image);
                unit_test::vk::DestroyImage(vk, generated);
                unit_test::vk::DestroyImage(vk, ui);
                if (readback.commandPool)
                    vkDestroyCommandPool(vk.device, readback.commandPool, nullptr);
            }
            if (debugMessenger != VK_NULL_HANDLE && vk.instance != VK_NULL_HANDLE)
            {
                auto destroyMessenger =
                    reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(vk.instance, "vkDestroyDebugUtilsMessengerEXT"));
                if (destroyMessenger)
                    destroyMessenger(vk.instance, debugMessenger, nullptr);
                debugMessenger = VK_NULL_HANDLE;
            }
            unit_test::vk::DestroyVulkanContext(vk);
            fixture = nullptr;
        }

        // Only WSI is substituted. Runtime publication, buffering, composition and GPU execution remain real.
        static VkResult VKAPI_CALL Create(VkDevice, const VkSwapchainCreateInfoKHR* info, const VkAllocationCallbacks*, VkSwapchainKHR* output)
        {
            if (fixture && info)
                fixture->lastCreatedMinImageCount = info->minImageCount;
            *output = reinterpret_cast<VkSwapchainKHR>(++fixture->createdSwapchainId);
            return VK_SUCCESS;
        }

        static void VKAPI_CALL Destroy(VkDevice, VkSwapchainKHR, const VkAllocationCallbacks*)
        {
        }

        static VkResult VKAPI_CALL Images(VkDevice, VkSwapchainKHR, uint32_t* count, VkImage* images)
        {
            if (!images)
            {
                *count = imageCount;
                return VK_SUCCESS;
            }
            const uint32_t copied = (std::min)(*count, imageCount);
            for (uint32_t i = 0; i < copied; ++i)
                images[i] = fixture->outputs[i].image;
            *count = copied;
            return copied == imageCount ? VK_SUCCESS : VK_INCOMPLETE;
        }

        static VkResult VKAPI_CALL SurfaceSupport(VkPhysicalDevice, uint32_t, VkSurfaceKHR, VkBool32* supported)
        {
            *supported = VK_TRUE;
            return VK_SUCCESS;
        }

        static VkResult VKAPI_CALL SurfaceCapabilities(VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR* capabilities)
        {
            if (fixture && fixture->surfaceCapabilitiesResult != VK_SUCCESS)
                return fixture->surfaceCapabilitiesResult;
            *capabilities               = {};
            capabilities->minImageCount = imageCount;
            capabilities->maxImageCount = 0;
            capabilities->supportedUsageFlags =
                fixture ? fixture->supportedSurfaceUsageFlags : (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
            return VK_SUCCESS;
        }

        static VkResult VKAPI_CALL Acquire(VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore semaphore, VkFence fence, uint32_t* index)
        {
            ++fixture->physicalAcquireCount;
            if (fixture->acquireResult != VK_SUCCESS)
                return fixture->acquireResult;
            *index = fixture->nextImage++ % imageCount;
            VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            submit.signalSemaphoreCount = semaphore ? 1u : 0u;
            submit.pSignalSemaphores    = &semaphore;
            return vkQueueSubmit(fixture->presentQueue, 1, &submit, fence);
        }

        static VkResult VKAPI_CALL Present(VkQueue queue, const VkPresentInfoKHR* info)
        {
            // FI presents one swapchain with a single completion semaphore.
            {
                std::lock_guard<std::mutex> lock(fixture->presentMutex);
                if (info->waitSemaphoreCount > 1 || info->swapchainCount != 1 || *info->pImageIndices >= imageCount ||
                    fixture->presentedImageCount == fixture->presentedImages.size())
                {
                    fixture->callbackFailed.store(true, std::memory_order_relaxed);
                    fixture->presentCv.notify_all();
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            VkSubmitInfo               submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            submit.waitSemaphoreCount = info->waitSemaphoreCount;
            submit.pWaitSemaphores    = info->pWaitSemaphores;
            submit.pWaitDstStageMask  = &stage;
            VkResult result           = vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE);
            if (result == VK_SUCCESS)
                result = vkQueueWaitIdle(queue);
            if (result != VK_SUCCESS)
            {
                fixture->callbackFailed.store(true, std::memory_order_relaxed);
                fixture->presentCv.notify_all();
                return result;
            }
            {
                std::lock_guard<std::mutex> lock(fixture->presentMutex);
                fixture->presentedImages[fixture->presentedImageCount++] = *info->pImageIndices;
            }
            fixture->presentCv.notify_all();
            if (info->pResults)
                *info->pResults = VK_SUCCESS;
            return VK_SUCCESS;
        }

        static VkResult VKAPI_CALL Counter(VkDevice device, VkSemaphore semaphore, uint64_t* value)
        {
            if (fixture->counterResult != VK_SUCCESS)
                return fixture->counterResult;
            if (fixture->counterZero)
            {
                *value = 0;
                return VK_SUCCESS;
            }
            return vkGetSemaphoreCounterValue(device, semaphore, value);
        }

        static void VKAPI_CALL Barriers(VkCommandBuffer              command,
                                        VkPipelineStageFlags         source,
                                        VkPipelineStageFlags         destination,
                                        VkDependencyFlags            dependencies,
                                        uint32_t                     memoryCount,
                                        const VkMemoryBarrier*       memory,
                                        uint32_t                     bufferCount,
                                        const VkBufferMemoryBarrier* buffers,
                                        uint32_t                     imageBarrierCount,
                                        const VkImageMemoryBarrier*  images)
        {
            // A composition batch transitions the background, UI and physical output images.
            constexpr size_t                                              maxCompositionImageBarriers = 3;
            std::array<VkImageMemoryBarrier, maxCompositionImageBarriers> translated{};
            if (imageBarrierCount > translated.size())
            {
                fixture->callbackFailed.store(true, std::memory_order_relaxed);
                return;
            }
            // Offscreen images cannot use PRESENT_SRC_KHR; use GENERAL at the simulated WSI boundary.
            for (uint32_t i = 0; i < imageBarrierCount; ++i)
            {
                auto& barrier = translated[i];
                barrier       = images[i];
                if (fixture->readback.queueFamilyIndex != fixture->vk.queueFamilyIndex && source == VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT &&
                    barrier.srcQueueFamilyIndex == fixture->readback.queueFamilyIndex && barrier.dstQueueFamilyIndex == fixture->vk.queueFamilyIndex)
                {
                    fixture->presentToGameReacquireBarrierCount.fetch_add(1, std::memory_order_relaxed);
                }
                if (fixture->trackedGeneratedImage != VK_NULL_HANDLE && barrier.image == fixture->trackedGeneratedImage)
                {
                    fixture->generatedImageBarrierCount.fetch_add(1, std::memory_order_relaxed);
                    if (barrier.oldLayout != barrier.newLayout)
                        fixture->generatedImageLayoutTransitionCount.fetch_add(1, std::memory_order_relaxed);
                }
                if (barrier.oldLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR)
                    barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                if (barrier.newLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR)
                    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            }
            vkCmdPipelineBarrier(command, source, destination, dependencies, memoryCount, memory, bufferCount, buffers, imageBarrierCount, translated.data());
        }

        static VkResult VKAPI_CALL CreateCommandPool(VkDevice                       device,
                                                     const VkCommandPoolCreateInfo* info,
                                                     const VkAllocationCallbacks*   alloc,
                                                     VkCommandPool*                 pool)
        {
            if (fixture->forbidPresentPoolAllocation && info->queueFamilyIndex == fixture->readback.queueFamilyIndex)
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            return vkCreateCommandPool(device, info, alloc, pool);
        }

        static VkResult VKAPI_CALL QueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence)
        {
            if (queue == fixture->vk.queue && fence == VK_NULL_HANDLE && count == 1 && !submits[0].commandBufferCount && submits[0].signalSemaphoreCount)
            {
                const uint32_t ordinal = fixture->gameCommandlessSubmitCount.fetch_add(1, std::memory_order_relaxed) + 1;
                if (fixture->failNextGameSignal.exchange(false))
                    return VK_ERROR_OUT_OF_HOST_MEMORY;
                uint32_t expectedOrdinal = ordinal;
                if (ordinal != 0 && fixture->failGameCommandlessSubmitOrdinal.compare_exchange_strong(expectedOrdinal, 0))
                    return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            if (queue == fixture->vk.queue && count == 1 && submits[0].commandBufferCount && fixture->failNextProducerCommands.exchange(false))
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            if (queue == fixture->presentQueue && count == 1 && submits[0].commandBufferCount && fixture->failNextPresentSubmit.exchange(false))
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            return vkQueueSubmit(queue, count, submits, fence);
        }

        static void VKAPI_CALL CopyImage(VkCommandBuffer    command,
                                         VkImage            srcImage,
                                         VkImageLayout      srcImageLayout,
                                         VkImage            dstImage,
                                         VkImageLayout      dstImageLayout,
                                         uint32_t           regionCount,
                                         const VkImageCopy* pRegions)
        {
            bool dstIsPhysicalOutput = false;
            for (const auto& output : fixture->outputs)
            {
                if (dstImage == output.image)
                {
                    dstIsPhysicalOutput = true;
                    break;
                }
            }
            if (srcImage == fixture->generated.image)
                ++fixture->generatedCopyCount;
            else if (!dstIsPhysicalOutput && srcImage != fixture->ui.image)
                ++fixture->realFrameToInterpCopyCount;
            vkCmdCopyImage(command, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions);
        }

        static PFN_vkVoidFunction VKAPI_CALL DeviceProc(VkDevice device, const char* name)
        {
            if (std::strcmp(name, "vkCreateCommandPool") == 0)
                return reinterpret_cast<PFN_vkVoidFunction>(CreateCommandPool);
            if (std::strcmp(name, "vkQueueSubmit") == 0)
                return reinterpret_cast<PFN_vkVoidFunction>(QueueSubmit);
            if (std::strcmp(name, "vkCreateSwapchainKHR") == 0)
                return reinterpret_cast<PFN_vkVoidFunction>(Create);
            if (std::strcmp(name, "vkDestroySwapchainKHR") == 0)
                return reinterpret_cast<PFN_vkVoidFunction>(Destroy);
            if (std::strcmp(name, "vkGetSwapchainImagesKHR") == 0)
                return reinterpret_cast<PFN_vkVoidFunction>(Images);
            if (std::strcmp(name, "vkAcquireNextImageKHR") == 0)
                return reinterpret_cast<PFN_vkVoidFunction>(Acquire);
            if (std::strcmp(name, "vkQueuePresentKHR") == 0)
                return reinterpret_cast<PFN_vkVoidFunction>(Present);
            if (std::strcmp(name, "vkGetSemaphoreCounterValue") == 0)
                return reinterpret_cast<PFN_vkVoidFunction>(Counter);
            if (std::strcmp(name, "vkCmdPipelineBarrier") == 0)
                return reinterpret_cast<PFN_vkVoidFunction>(Barriers);
            if (std::strcmp(name, "vkCmdCopyImage") == 0)
                return reinterpret_cast<PFN_vkVoidFunction>(CopyImage);
            if (std::strcmp(name, "vkGetDeviceProcAddr") == 0)
                return reinterpret_cast<PFN_vkVoidFunction>(DeviceProc);
            if (std::strcmp(name, "vkSetDebugUtilsObjectNameEXT") == 0 || std::strcmp(name, "vkSetHdrMetadataEXT") == 0 ||
                std::strcmp(name, "vkGetPastPresentationTimingGOOGLE") == 0 || std::strcmp(name, "vkGetRefreshCycleDurationGOOGLE") == 0)
                return nullptr;
            return vkGetDeviceProcAddr(device, name);
        }

        static PFN_vkVoidFunction VKAPI_CALL InstanceProc(VkInstance instance, const char* name)
        {
            if (std::strcmp(name, "vkGetPhysicalDeviceSurfaceSupportKHR") == 0)
                return reinterpret_cast<PFN_vkVoidFunction>(SurfaceSupport);
            return vkGetInstanceProcAddr(instance, name);
        }

        bool Initialize(bool useTransferOnlyPresentFamily = false, bool enableValidation = false)
        {
            fixture = this;
            if (!unit_test::vk::InitializeVulkanContext(vk, &error, enableValidation))
                return false;
            if (enableValidation)
            {
                auto createMessenger =
                    reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(vk.instance, "vkCreateDebugUtilsMessengerEXT"));
                if (createMessenger)
                {
                    VkDebugUtilsMessengerCreateInfoEXT messengerInfo{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
                    messengerInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
                    messengerInfo.messageType     = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                                                VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
                    messengerInfo.pfnUserCallback = DebugCallback;
                    messengerInfo.pUserData       = this;
                    createMessenger(vk.instance, &messengerInfo, nullptr, &debugMessenger);
                }
                if (!vk.validationLayerEnabled || debugMessenger == VK_NULL_HANDLE)
                {
                    skipped = true;
                    unit_test::MarkTestSkipped("Validation-enabled Layer fixture requires VK_LAYER_KHRONOS_validation and VK_EXT_debug_utils.");
                    return false;
                }
            }
            uint32_t count = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(vk.physicalDevice, &count, nullptr);
            std::vector<VkQueueFamilyProperties> families(count);
            vkGetPhysicalDeviceQueueFamilyProperties(vk.physicalDevice, &count, families.data());
            const auto& family             = families[vk.queueFamilyIndex];
            uint32_t    presentFamilyIndex = vk.queueFamilyIndex;
            if (useTransferOnlyPresentFamily)
            {
                bool foundTransferOnly = false;
                for (uint32_t i = 0; i < count; ++i)
                {
                    const auto flags = families[i].queueFlags;
                    if (families[i].queueCount >= 1 && (flags & VK_QUEUE_TRANSFER_BIT) && !(flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)))
                    {
                        presentFamilyIndex = i;
                        foundTransferOnly  = true;
                        break;
                    }
                }
                if (!foundTransferOnly || !(family.queueFlags & VK_QUEUE_GRAPHICS_BIT) || !(family.queueFlags & VK_QUEUE_COMPUTE_BIT))
                {
                    skipped = true;
                    unit_test::MarkTestSkipped("Transfer-only present queue family test requires a dedicated VK_QUEUE_TRANSFER_BIT-only family.");
                    return false;
                }
            }
            else if (family.queueCount < 2 || !(family.queueFlags & VK_QUEUE_GRAPHICS_BIT) || !(family.queueFlags & VK_QUEUE_COMPUTE_BIT))
            {
                skipped = true;
                unit_test::MarkTestSkipped("Layer composition fixture requires two graphics/compute queues in the selected family.");
                return false;
            }
            VkPhysicalDeviceTimelineSemaphoreFeatures timeline{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
            VkPhysicalDeviceFeatures2                 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            features.pNext = &timeline;
            vkGetPhysicalDeviceFeatures2(vk.physicalDevice, &features);
            if (!timeline.timelineSemaphore)
            {
                skipped = true;
                unit_test::MarkTestSkipped("Layer composition fixture requires timeline semaphores.");
                return false;
            }
            vkDestroyCommandPool(vk.device, vk.commandPool, nullptr);
            vk.commandPool = VK_NULL_HANDLE;
            vkDestroyDevice(vk.device, nullptr);
            vk.device                                         = VK_NULL_HANDLE;
            const float                          priorities[] = {1.0f, 1.0f};
            std::vector<VkDeviceQueueCreateInfo> queueCreateInfos;
            if (presentFamilyIndex == vk.queueFamilyIndex)
            {
                VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
                q.queueFamilyIndex = vk.queueFamilyIndex;
                q.queueCount       = 2;
                q.pQueuePriorities = priorities;
                queueCreateInfos.push_back(q);
            }
            else
            {
                VkDeviceQueueCreateInfo qGame{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
                qGame.queueFamilyIndex = vk.queueFamilyIndex;
                qGame.queueCount       = 1;
                qGame.pQueuePriorities = priorities;
                VkDeviceQueueCreateInfo qPres{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
                qPres.queueFamilyIndex = presentFamilyIndex;
                qPres.queueCount       = 1;
                qPres.pQueuePriorities = priorities;
                queueCreateInfos.push_back(qGame);
                queueCreateInfos.push_back(qPres);
            }
            VkDeviceCreateInfo device{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
            device.pNext                = &timeline;
            device.queueCreateInfoCount = static_cast<uint32_t>(queueCreateInfos.size());
            device.pQueueCreateInfos    = queueCreateInfos.data();
            if (vkCreateDevice(vk.physicalDevice, &device, nullptr, &vk.device) != VK_SUCCESS)
                return false;
            vkGetDeviceQueue(vk.device, vk.queueFamilyIndex, 0, &vk.queue);
            vkGetDeviceQueue(vk.device, presentFamilyIndex, presentFamilyIndex == vk.queueFamilyIndex ? 1u : 0u, &presentQueue);
            VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pool.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            pool.queueFamilyIndex = vk.queueFamilyIndex;
            if (vkCreateCommandPool(vk.device, &pool, nullptr, &vk.commandPool) != VK_SUCCESS)
                return false;
            readback                  = vk;
            readback.queue            = presentQueue;
            readback.queueFamilyIndex = presentFamilyIndex;
            readback.commandPool      = VK_NULL_HANDLE;
            VkCommandPoolCreateInfo readbackPool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            readbackPool.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            readbackPool.queueFamilyIndex = presentFamilyIndex;
            if (vkCreateCommandPool(vk.device, &readbackPool, nullptr, &readback.commandPool) != VK_SUCCESS)
                return false;
            constexpr VkImageUsageFlags usage =
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            for (auto& output : outputs)
                if (!unit_test::vk::CreateImage2D(vk, imageSize, imageSize, imageFormat, usage, output, &error))
                    return false;
            if (!unit_test::vk::CreateImage2D(vk, imageSize, imageSize, imageFormat, usage, generated, &error))
                return false;
            if (!unit_test::vk::CreateImage2D(vk, imageSize, imageSize, imageFormat, usage, ui, &error))
                return false;
            runtime = NGFiGetRuntimeApi(NGFiRuntimeVersion, sizeof(NGFiRuntimeApi));
            VkDeviceContext dispatch{};
            dispatch.vkDevice              = vk.device;
            dispatch.vkPhysicalDevice      = vk.physicalDevice;
            dispatch.vkInstance            = vk.instance;
            dispatch.vkDeviceProcAddr      = DeviceProc;
            dispatch.vkGetInstanceProcAddr = InstanceProc;
            if (!runtime || !runtime->initialize(&dispatch))
                return false;
            const auto module = LoadLayerModule();
            // The borrowed provider retains its module handle for the process lifetime.
            if (!module)
                return false;
            ffx::QueryDescLayerContextVK query{};
            query.layerModule = module;
            query.pOutContext = &context;
            if (ffxQuery(nullptr, &query.header) != FFX_API_RETURN_OK || !context)
                return false;
            ffx::ConfigureDescLayerFrameGenerationVK enable{};
            enable.frameGenerationEnabled = 1;
            if (ffxConfigure(&context, &enable.header) != FFX_API_RETURN_OK)
                return false;
            VkSwapchainCreateInfoKHR create{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
            create.minImageCount    = imageCount;
            create.imageFormat      = imageFormat;
            create.imageColorSpace  = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
            create.imageExtent      = {imageSize, imageSize};
            create.imageArrayLayers = 1;
            create.imageUsage       = usage;
            create.preTransform     = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
            create.compositeAlpha   = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
            create.presentMode      = VK_PRESENT_MODE_IMMEDIATE_KHR;
            NGFiSwapchainCreate wsi{};
            wsi.queues              = {vk.device, vk.physicalDevice, vk.queue, vk.queueFamilyIndex, presentQueue, presentFamilyIndex};
            wsi.create              = Create;
            wsi.surfaceCapabilities = SurfaceCapabilities;
            if (runtime->createSwapchain(vk.device, &create, nullptr, &swapchain, &wsi) != VK_SUCCESS)
                return false;
            uint32_t queriedCount = 0;
            if (lastCreatedMinImageCount != imageCount || runtime->getImages(vk.device, swapchain, &queriedCount, nullptr, Images) != VK_SUCCESS ||
                queriedCount != imageCount)
                return false;
            FfxApiLayerStatusVK         status{};
            ffx::QueryDescLayerStatusVK statusQuery{};
            statusQuery.pOutStatus = &status;
            return ffxQuery(&context, &statusQuery.header) == FFX_API_RETURN_OK && status.swapchainId && status.frameGenerationEnabled;
        }

        bool Render(float alpha, bool premultiplied, bool updateInput = true, bool allowSkippedPresent = false, size_t expectedPresentCount = 0)
        {
            pixels.clear();
            {
                std::lock_guard<std::mutex> lock(presentMutex);
                presentedImageCount = 0;
            }
            generatedCopyCount         = 0;
            realFrameToInterpCopyCount = 0;
            const float scale          = premultiplied ? alpha : 1.0f;
            if (!unit_test::vk::ClearImage(vk, generated, generatedColor, &error))
                return false;
            if (!unit_test::vk::ClearImage(vk, ui, {0.8f * scale, 0.2f * scale, 0.4f * scale, alpha}, &error))
                return false;
            VkCommandBuffer command = VK_NULL_HANDLE;
            if (!unit_test::vk::BeginCommandBuffer(vk, command, &error))
                return false;
            VkImageMemoryBarrier barriers[2]{};
            barriers[0].sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            barriers[0].srcAccessMask       = VK_ACCESS_MEMORY_WRITE_BIT;
            barriers[0].dstAccessMask       = VK_ACCESS_SHADER_READ_BIT;
            barriers[0].oldLayout           = generated.layout;
            barriers[0].newLayout           = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barriers[0].image               = generated.image;
            barriers[0].subresourceRange    = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            barriers[1]                     = barriers[0];
            barriers[1].oldLayout           = ui.layout;
            barriers[1].image               = ui.image;
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 2, barriers);
            if (!unit_test::vk::SubmitCommandBuffer(vk, command, &error))
                return false;
            generated.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            ui.layout        = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            if (updateInput)
            {
                ffx::ConfigureDescLayerInputVK input{};
                input.flags          = FFX_API_LAYER_INPUT_UI_VK | FFX_API_LAYER_INPUT_GENERATED_VK | (premultiplied ? FFX_API_LAYER_INPUT_UI_PREMUL_VK : 0u);
                input.generatedImage = generated.image;
                input.uiImage        = ui.image;
                input.uiFormat       = imageFormat;
                input.width          = imageSize;
                input.height         = imageSize;
                if (ffxConfigure(&context, &input.header) != FFX_API_RETURN_OK)
                    return false;
            }
            VkFence           fence = VK_NULL_HANDLE;
            VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (vkCreateFence(vk.device, &fenceInfo, nullptr, &fence) != VK_SUCCESS)
                return false;
            uint32_t index  = 0;
            VkResult result = runtime->acquireNextImage(vk.device, swapchain, UINT64_MAX, VK_NULL_HANDLE, fence, &index, Acquire);
            if (result == VK_SUCCESS)
                result = vkWaitForFences(vk.device, 1, &fence, VK_TRUE, fenceWaitTimeoutNs);
            vkDestroyFence(vk.device, fence, nullptr);
            if (result != VK_SUCCESS)
                return false;
            uint32_t                        count = imageCount;
            std::array<VkImage, imageCount> images{};
            if (runtime->getImages(vk.device, swapchain, &count, images.data(), Images) != VK_SUCCESS || index >= count)
                return false;
            unit_test::vk::Image background{};
            background.image             = images[index];
            background.createInfo.format = imageFormat;
            background.createInfo.extent = {imageSize, imageSize, 1};
            background.layout            = VK_IMAGE_LAYOUT_UNDEFINED;
            if (!unit_test::vk::ClearImage(vk, background, backgroundColor, &error))
                return false;
            VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
            present.swapchainCount = 1;
            present.pSwapchains    = &swapchain;
            present.pImageIndices  = &index;
            present.pResults       = presentResults;
            presentResult          = runtime->present(vk.queue, &present, Present);
            const bool presentOk   = (presentResult == VK_SUCCESS) || (allowSkippedPresent && presentResult == VK_TIMEOUT);
            if (!presentOk || runtime->waitDeviceIdle(vk.device, vkDeviceWaitIdle) != VK_SUCCESS)
                return false;
            size_t                           localPresentedCount = 0;
            std::array<uint32_t, imageCount> localPresentedImages{};
            {
                std::unique_lock<std::mutex> lock(presentMutex);
                if (expectedPresentCount > 0)
                {
                    if (!presentCv.wait_for(lock, std::chrono::seconds(2), [&]() {
                            return presentedImageCount >= expectedPresentCount || callbackFailed.load(std::memory_order_relaxed);
                        }))
                    {
                        error = "Timed out waiting for physical present callbacks";
                        return false;
                    }
                }
                localPresentedCount  = presentedImageCount;
                localPresentedImages = presentedImages;
            }
            if (callbackFailed.load(std::memory_order_relaxed) || (!allowSkippedPresent && !localPresentedCount))
            {
                error = "Layer callbacks failed, exceeded fixture bounds or produced no physical output";
                return false;
            }
            pixels.resize(localPresentedCount);
            for (size_t i = 0; i < localPresentedCount; ++i)
            {
                auto& output  = outputs[localPresentedImages[i]];
                output.layout = VK_IMAGE_LAYOUT_GENERAL;
                if (!unit_test::vk::ReadbackColorImage(readback, output, pixels[i], &error))
                    return false;
            }
            return true;
        }
    };
}  // namespace

// Exercise the real Layer exports and public FFX API with pacing default OFF; only downstream Vulkan is mocked.
// Queue/FG settings must not initialize FI or wrap swapchains, while supported ARM extension injection remains active.
// Acquire/present preserve downstream results across swapchain recreation; late pacing enable is rejected. No GPU work is tested.
UNIT_TEST_CASE(layer, pacing_disabled_passthrough)
{
    PacingFixture test;
    UNIT_TEST_CHECK(test.Initialize());
    ffx::ConfigureDescLayerQueueRolesVK queues{};
    queues.presentQueueIndex = 1;
    UNIT_TEST_CHECK(ffxConfigure(&test.context, &queues.header) == FFX_API_RETURN_OK);
    ffx::ConfigureDescLayerFrameGenerationVK fg{};
    fg.frameGenerationEnabled = 1;
    UNIT_TEST_CHECK(ffxConfigure(&test.context, &fg.header) == FFX_API_RETURN_OK);
    for (bool armSupported : {false, true})
    {
        test.armSupported = armSupported;
        VkDeviceCreateInfo nullExtensionInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        nullExtensionInfo.enabledExtensionCount = 1;
        VkDevice rejectedDevice                 = VK_NULL_HANDLE;
        // Dispatchable test handles expose the loader dispatch key as their first word.
        UNIT_TEST_CHECK(LayerFunction<PFN_vkCreateDevice>("vkCreateDevice")(
                            reinterpret_cast<VkPhysicalDevice>(&test.instanceKey), &nullExtensionInfo, nullptr, &rejectedDevice) ==
                        VK_ERROR_INITIALIZATION_FAILED);
        UNIT_TEST_CHECK(test.Create());
        UNIT_TEST_CHECK(test.injected == armSupported);
        UNIT_TEST_CHECK(!test.fiSetupRequested && test.queueRequests == 0);
        ffx::ConfigureDescLayerPacingEnableVK pacing{};
        pacing.pacingEnabled = 1;
        UNIT_TEST_CHECK(ffxConfigure(&test.context, &pacing.header) == FFX_API_RETURN_ERROR_PARAMETER);
        VkQueue queue = VK_NULL_HANDLE;
        LayerFunction<PFN_vkGetDeviceQueue>("vkGetDeviceQueue")(test.device, 0, 0, &queue);
        // Vulkan proc-addr symbols and queries return untyped function pointers that must be cast to each command's PFN_vk* signature.
        const auto getInstanceProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
#if defined(_WIN32)
            GetProcAddress(static_cast<HMODULE>(LoadLayerModule()), "vkGetInstanceProcAddr")
#else
            dlsym(LoadLayerModule(), "vkGetInstanceProcAddr")
#endif
        );
        UNIT_TEST_CHECK(getInstanceProc(test.instance, nullptr) == nullptr);
        UNIT_TEST_CHECK(getInstanceProc(test.instance, "vkSetHdrMetadataEXT") == nullptr &&
                        getInstanceProc(test.instance, "vkGetRefreshCycleDurationGOOGLE") == nullptr);
        UNIT_TEST_CHECK(getInstanceProc(VK_NULL_HANDLE, "vkSetHdrMetadataEXT") != nullptr &&
                        getInstanceProc(VK_NULL_HANDLE, "vkGetRefreshCycleDurationGOOGLE") != nullptr);
        const auto getDeviceProc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(getInstanceProc(test.instance, "vkGetDeviceProcAddr"));
        UNIT_TEST_CHECK(getDeviceProc != nullptr);
        UNIT_TEST_CHECK(getDeviceProc(test.device, nullptr) == nullptr);
        UNIT_TEST_CHECK(getDeviceProc(VK_NULL_HANDLE, "vkQueueSubmit") == nullptr);
        const auto deviceQueueSubmit     = reinterpret_cast<PFN_vkQueueSubmit>(getDeviceProc(test.device, "vkQueueSubmit"));
        const auto deviceQueueSubmit2    = reinterpret_cast<PFN_vkQueueSubmit2>(getDeviceProc(test.device, "vkQueueSubmit2"));
        const auto deviceQueueBindSparse = reinterpret_cast<PFN_vkQueueBindSparse>(getDeviceProc(test.device, "vkQueueBindSparse"));
        const auto deviceQueueWaitIdle   = reinterpret_cast<PFN_vkQueueWaitIdle>(getDeviceProc(test.device, "vkQueueWaitIdle"));
        const auto deviceDeviceWaitIdle  = reinterpret_cast<PFN_vkDeviceWaitIdle>(getDeviceProc(test.device, "vkDeviceWaitIdle"));
        UNIT_TEST_CHECK(deviceQueueSubmit == PacingFixture::Submit && deviceQueueSubmit2 == PacingFixture::Submit2 &&
                        deviceQueueBindSparse == PacingFixture::BindSparse && deviceQueueWaitIdle == PacingFixture::QueueWait &&
                        deviceDeviceWaitIdle == PacingFixture::Wait);
        UNIT_TEST_CHECK(getDeviceProc(test.device, "vkQueueSubmit2KHR") == nullptr);
        const auto instanceQueueSubmit     = reinterpret_cast<PFN_vkQueueSubmit>(getInstanceProc(test.instance, "vkQueueSubmit"));
        const auto instanceQueueSubmit2    = reinterpret_cast<PFN_vkQueueSubmit2>(getInstanceProc(test.instance, "vkQueueSubmit2"));
        const auto instanceQueueBindSparse = reinterpret_cast<PFN_vkQueueBindSparse>(getInstanceProc(test.instance, "vkQueueBindSparse"));
        const auto instanceQueueWaitIdle   = reinterpret_cast<PFN_vkQueueWaitIdle>(getInstanceProc(test.instance, "vkQueueWaitIdle"));
        const auto instanceDeviceWaitIdle  = reinterpret_cast<PFN_vkDeviceWaitIdle>(getInstanceProc(test.instance, "vkDeviceWaitIdle"));
        UNIT_TEST_CHECK(instanceQueueSubmit && instanceQueueSubmit != PacingFixture::Submit);
        UNIT_TEST_CHECK(instanceQueueSubmit2 && instanceQueueSubmit2 != PacingFixture::Submit2);
        UNIT_TEST_CHECK(instanceQueueBindSparse && instanceQueueBindSparse != PacingFixture::BindSparse);
        UNIT_TEST_CHECK(instanceQueueBindSparse(VK_NULL_HANDLE, 0, nullptr, VK_NULL_HANDLE) == VK_ERROR_DEVICE_LOST);
        UNIT_TEST_CHECK(instanceQueueWaitIdle && instanceQueueWaitIdle != PacingFixture::QueueWait);
        UNIT_TEST_CHECK(instanceDeviceWaitIdle && instanceDeviceWaitIdle != PacingFixture::Wait);
        UNIT_TEST_CHECK(getInstanceProc(test.instance, "vkQueueSubmit2KHR") == nullptr);
        const uint32_t lookupsBeforeHotPath = test.deviceProcLookups;
        UNIT_TEST_CHECK(instanceQueueSubmit(queue, 0, nullptr, VK_NULL_HANDLE) == VK_SUCCESS);
        UNIT_TEST_CHECK(instanceQueueSubmit2(queue, 0, nullptr, VK_NULL_HANDLE) == VK_SUCCESS);
        UNIT_TEST_CHECK(instanceQueueBindSparse(queue, 0, nullptr, VK_NULL_HANDLE) == VK_SUCCESS);
        UNIT_TEST_CHECK(instanceQueueWaitIdle(queue) == VK_SUCCESS);
        UNIT_TEST_CHECK(instanceDeviceWaitIdle(test.device) == VK_SUCCESS);
        UNIT_TEST_CHECK(test.deviceProcLookups == lookupsBeforeHotPath);
        VkSwapchainCreateInfoKHR create{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        create.imageExtent       = {imageSize, imageSize};
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        UNIT_TEST_CHECK(LayerFunction<PFN_vkCreateSwapchainKHR>("vkCreateSwapchainKHR")(test.device, &create, nullptr, &swapchain) == VK_SUCCESS);
        UNIT_TEST_CHECK(swapchain == reinterpret_cast<VkSwapchainKHR>(&test));
        uint32_t index = 0;
        UNIT_TEST_CHECK(LayerFunction<PFN_vkAcquireNextImageKHR>("vkAcquireNextImageKHR")(test.device, swapchain, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, &index) ==
                        VK_SUBOPTIMAL_KHR);
        VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        present.swapchainCount   = 1;
        present.pSwapchains      = &swapchain;
        present.pImageIndices    = &index;
        VkResult swapchainResult = VK_NOT_READY;
        present.pResults         = &swapchainResult;
        UNIT_TEST_CHECK(LayerFunction<PFN_vkQueuePresentKHR>("vkQueuePresentKHR")(queue, &present) == VK_SUBOPTIMAL_KHR);
        UNIT_TEST_CHECK(swapchainResult == VK_SUBOPTIMAL_KHR);
        FfxApiLayerStatusVK         status{};
        ffx::QueryDescLayerStatusVK query{};
        query.pOutStatus = &status;
        UNIT_TEST_CHECK(ffxQuery(&test.context, &query.header) == FFX_API_RETURN_OK);
        UNIT_TEST_CHECK(!status.swapchainId && status.recreationState == FFX_API_LAYER_RECREATION_STATE_INACTIVE && status.physicalPresentCount == 0);
        ffx::QueryDescLayerDirectOutputVK output{};
        output.width = output.height    = imageSize;
        output.status                   = FFX_API_LAYER_OUTPUT_READY_VK;
        output.output.resource          = &test;
        output.output.description.width = imageSize;
        UNIT_TEST_CHECK(ffxQuery(&test.context, &output.header) == FFX_API_RETURN_OK && output.status == FFX_API_LAYER_OUTPUT_UNAVAILABLE_VK);
        UNIT_TEST_CHECK(!output.output.resource && output.output.description.width == 0);
        LayerFunction<PFN_vkDestroySwapchainKHR>("vkDestroySwapchainKHR")(test.device, swapchain, nullptr);
        // Recreate a swapchain without changing the locked device configuration.
        UNIT_TEST_CHECK(LayerFunction<PFN_vkCreateSwapchainKHR>("vkCreateSwapchainKHR")(test.device, &create, nullptr, &swapchain) == VK_SUCCESS);
        UNIT_TEST_CHECK(swapchain == reinterpret_cast<VkSwapchainKHR>(&test));
        LayerFunction<PFN_vkDestroySwapchainKHR>("vkDestroySwapchainKHR")(test.device, swapchain, nullptr);
        UNIT_TEST_CHECK(LayerFunction<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle")(test.device) == VK_SUCCESS);
        LayerFunction<PFN_vkDestroyDevice>("vkDestroyDevice")(test.device, nullptr);
        test.device        = VK_NULL_HANDLE;
        test.queueRequests = 0;
    }
    UNIT_TEST_CHECK(test.destroyedSwapchains == 4 && test.queueSubmits == 2 && test.queueSubmit2s == 2 && test.queueBindSparses == 2 && test.queueWaits == 2 &&
                    !test.fiSetupRequested);
    return true;
}

UNIT_TEST_CASE(layer, present_results)
{
    LayerFixture test;
    if (!test.Initialize())
    {
        if (test.skipped)
            return true;
        UNIT_TEST_FAIL(test.error.empty() ? "Layer fixture initialization failed" : "Layer fixture: " + test.error);
    }
    VkResult swapchainResult = VK_NOT_READY;
    test.presentResults      = &swapchainResult;
    UNIT_TEST_CHECK(test.Render(0.0f, false, true, false, 2));
    UNIT_TEST_CHECK(swapchainResult == test.presentResult);

    ffx::ConfigureDescLayerFrameGenerationVK disable{};
    UNIT_TEST_CHECK(ffxConfigure(&test.context, &disable.header) == FFX_API_RETURN_OK);
    test.acquireResult = VK_ERROR_OUT_OF_DATE_KHR;
    UNIT_TEST_CHECK(!test.Render(0.0f, false));
    UNIT_TEST_CHECK(test.presentResult == VK_ERROR_OUT_OF_DATE_KHR);
    UNIT_TEST_CHECK(swapchainResult == test.presentResult);
    UNIT_TEST_CHECK(test.runtime->waitDeviceIdle(test.vk.device, vkDeviceWaitIdle) == VK_SUCCESS);
    return true;
}

UNIT_TEST_CASE(layer, fg_enabled_acquire_failures)
{
    LayerFixture test;
    if (!test.Initialize())
    {
        if (test.skipped)
            return true;
        UNIT_TEST_FAIL(test.error.empty() ? "Layer fixture initialization failed" : "Layer fixture: " + test.error);
    }
    VkResult swapchainResult = VK_NOT_READY;
    test.presentResults      = &swapchainResult;
    UNIT_TEST_CHECK(test.Render(0.0f, false, true, false, 2));
    UNIT_TEST_CHECK(swapchainResult == VK_SUCCESS);

    // Inject VK_ERROR_OUT_OF_DATE_KHR (supported by presenter-thread FFX_ASSERT in Debug builds) and verify
    // error propagation without physical output or presenter deadlock.
    test.acquireResult = VK_ERROR_OUT_OF_DATE_KHR;
    UNIT_TEST_CHECK(!test.Render(0.0f, false, true));
    UNIT_TEST_CHECK(test.runtime->waitDeviceIdle(test.vk.device, vkDeviceWaitIdle) == VK_SUCCESS);
    test.presentResult = VK_NOT_READY;
    swapchainResult    = VK_NOT_READY;
    UNIT_TEST_CHECK(!test.Render(0.0f, false, true));
    UNIT_TEST_CHECK(test.presentResult == VK_ERROR_OUT_OF_DATE_KHR);
    UNIT_TEST_CHECK(swapchainResult == VK_ERROR_OUT_OF_DATE_KHR);
    UNIT_TEST_CHECK(test.runtime->waitDeviceIdle(test.vk.device, vkDeviceWaitIdle) == VK_SUCCESS);
    {
        std::lock_guard<std::mutex> lock(test.presentMutex);
        UNIT_TEST_CHECK(test.presentedImageCount == 0);
    }

    test.acquireResult = VK_SUCCESS;
    return true;
}

UNIT_TEST_CASE(layer, api_parameter_and_pacing_mode_validation)
{
    UNIT_TEST_CHECK(LoadLayerModule() != nullptr);

    ffx::QueryDescLayerContextVK badCtxQuery{};
    badCtxQuery.layerModule = LoadLayerModule();
    badCtxQuery.pOutContext = nullptr;
    UNIT_TEST_CHECK(ffxQuery(nullptr, &badCtxQuery.header) == FFX_API_RETURN_ERROR_PARAMETER);

    ffxContext context      = nullptr;
    badCtxQuery.layerModule = nullptr;
    badCtxQuery.pOutContext = &context;
    UNIT_TEST_CHECK(ffxQuery(nullptr, &badCtxQuery.header) == FFX_API_RETURN_ERROR_PARAMETER);

    ffx::QueryDescLayerContextVK validCtxQuery{};
    validCtxQuery.layerModule = LoadLayerModule();
    validCtxQuery.pOutContext = &context;
    UNIT_TEST_CHECK(ffxQuery(nullptr, &validCtxQuery.header) == FFX_API_RETURN_OK && context != nullptr);

    // Passing a non-null context to QueryDescLayerContextVK must be rejected.
    ffxContext rejectedOut    = nullptr;
    validCtxQuery.pOutContext = &rejectedOut;
    UNIT_TEST_CHECK(ffxQuery(&context, &validCtxQuery.header) == FFX_API_RETURN_ERROR_PARAMETER);

    // Mismatched layer module handle must fail once the Layer context is bound.
    int        dummy          = 0;
    ffxContext mismatchedCtx  = nullptr;
    validCtxQuery.layerModule = &dummy;
    validCtxQuery.pOutContext = &mismatchedCtx;
    UNIT_TEST_CHECK(ffxQuery(nullptr, &validCtxQuery.header) == FFX_API_RETURN_ERROR_PARAMETER);

    // Unknown descriptor type and non-null pNext on ffxConfigure / ffxQuery.
    ffxConfigureDescHeader unknownCfg{};
    unknownCfg.type = FFX_API_EFFECT_ID_LAYER_VK | 0xFFFFu;
    UNIT_TEST_CHECK(ffxConfigure(&context, &unknownCfg) == FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE);

    ffxQueryDescHeader unknownQry{};
    unknownQry.type = FFX_API_EFFECT_ID_LAYER_VK | 0xFFFFu;
    UNIT_TEST_CHECK(ffxQuery(&context, &unknownQry) == FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE);

    ffx::QueryDescLayerStatusVK badStatus{};
    badStatus.pOutStatus = nullptr;
    UNIT_TEST_CHECK(ffxQuery(&context, &badStatus.header) == FFX_API_RETURN_ERROR_PARAMETER);
    FfxApiLayerStatusVK status{};
    badStatus.pOutStatus   = &status;
    badStatus.header.pNext = &unknownQry;
    UNIT_TEST_CHECK(ffxQuery(&context, &badStatus.header) == FFX_API_RETURN_ERROR_PARAMETER);

    ffx::ConfigureDescLayerFrameGenerationVK badFg{};
    badFg.frameGenerationEnabled = 2;
    UNIT_TEST_CHECK(ffxConfigure(&context, &badFg.header) == FFX_API_RETURN_ERROR_PARAMETER);

    ffx::ConfigureDescLayerPacingModeVK pacingMode{};
    pacingMode.framePacingMode = FFX_API_LAYER_PACING_MODE_FEEDBACK;
#if defined(__ANDROID__)
    for (const uint32_t validMode : {FFX_API_LAYER_PACING_MODE_SOURCE_TARGET, FFX_API_LAYER_PACING_MODE_FEEDBACK, FFX_API_LAYER_PACING_MODE_RELATIVE_DEADLINE})
    {
        pacingMode.framePacingMode = validMode;
        UNIT_TEST_CHECK(ffxConfigure(&context, &pacingMode.header) == FFX_API_RETURN_OK);
    }
    pacingMode.framePacingMode = 3;
    UNIT_TEST_CHECK(ffxConfigure(&context, &pacingMode.header) == FFX_API_RETURN_ERROR_PARAMETER);
    pacingMode.framePacingMode = FFX_API_LAYER_PACING_MODE_FEEDBACK;
    UNIT_TEST_CHECK(ffxConfigure(&context, &pacingMode.header) == FFX_API_RETURN_OK);
#else
    UNIT_TEST_CHECK(ffxConfigure(&context, &pacingMode.header) == FFX_API_RETURN_NO_PROVIDER);
#endif
    pacingMode.header.pNext = &unknownCfg;
    UNIT_TEST_CHECK(ffxConfigure(&context, &pacingMode.header) == FFX_API_RETURN_ERROR_PARAMETER);

    ffx::ConfigureDescLayerTargetHzVK targetHz{};
    targetHz.targetOutputHz = 60u;
#if defined(__ANDROID__)
    for (const uint32_t hz : {60u, 120u, 0u})
    {
        targetHz.targetOutputHz = hz;
        UNIT_TEST_CHECK(ffxConfigure(&context, &targetHz.header) == FFX_API_RETURN_OK);
    }
    targetHz.targetOutputHz = 1001u;
    UNIT_TEST_CHECK(ffxConfigure(&context, &targetHz.header) == FFX_API_RETURN_ERROR_PARAMETER);
#else
    UNIT_TEST_CHECK(ffxConfigure(&context, &targetHz.header) == FFX_API_RETURN_NO_PROVIDER);
#endif
    targetHz.header.pNext = &unknownCfg;
    UNIT_TEST_CHECK(ffxConfigure(&context, &targetHz.header) == FFX_API_RETURN_ERROR_PARAMETER);
    return true;
}

UNIT_TEST_CASE(layer, failed_submission_does_not_present)
{
    for (bool passthrough : {false, true})
        for (bool failGameSignal : {false, true})
        {
            LayerFixture test;
            if (!test.Initialize(!failGameSignal))
            {
                if (test.skipped)
                    return true;
                UNIT_TEST_FAIL(test.error);
            }
            if (passthrough)
            {
                ffx::ConfigureDescLayerFrameGenerationVK disable{};
                UNIT_TEST_CHECK(ffxConfigure(&test.context, &disable.header) == FFX_API_RETURN_OK);
                test.failNextPresentSubmit = !failGameSignal;
            }
            else
                test.failNextProducerCommands = !failGameSignal;
            test.failNextGameSignal = failGameSignal;

            UNIT_TEST_CHECK(!test.Render(0.0f, false, false));
            UNIT_TEST_CHECK(!test.failNextProducerCommands && !test.failNextPresentSubmit && !test.failNextGameSignal);
            UNIT_TEST_CHECK(test.presentResult == VK_ERROR_OUT_OF_HOST_MEMORY);
            UNIT_TEST_CHECK(test.runtime->waitDeviceIdle(test.vk.device, vkDeviceWaitIdle) == VK_SUCCESS);
            std::lock_guard<std::mutex> lock(test.presentMutex);
            UNIT_TEST_CHECK(test.presentedImageCount == 0);
        }

    // Verify callback-failure fallback submissions (ordinal 2: VkCommands::drop(), ordinal 3: fallback interpolationSemaphore signal)
    // propagate VkResult errors without leaving the presenter blocked on an unsignaled timeline value.
    for (uint32_t failOrdinal : {2u, 3u})
    {
        LayerFixture test;
        if (!test.Initialize(false))
        {
            if (test.skipped)
                return true;
            UNIT_TEST_FAIL(test.error);
        }
        test.gameCommandlessSubmitCount.store(0, std::memory_order_relaxed);
        test.failGameCommandlessSubmitOrdinal.store(failOrdinal, std::memory_order_relaxed);
        UNIT_TEST_CHECK(!test.Render(0.0f, false, false));
        UNIT_TEST_CHECK(test.failGameCommandlessSubmitOrdinal.load(std::memory_order_relaxed) == 0);
        UNIT_TEST_CHECK(test.presentResult == VK_ERROR_OUT_OF_HOST_MEMORY);
        UNIT_TEST_CHECK(test.runtime->waitDeviceIdle(test.vk.device, vkDeviceWaitIdle) == VK_SUCCESS);
        std::lock_guard<std::mutex> lock(test.presentMutex);
        UNIT_TEST_CHECK(test.presentedImageCount == 0);
    }
    return true;
}

UNIT_TEST_CASE(layer, passthrough_pool_exhaustion_stops_acquire)
{
    LayerFixture test;
    if (!test.Initialize(true))
    {
        if (test.skipped)
            return true;
        UNIT_TEST_FAIL(test.error);
    }
    ffx::ConfigureDescLayerFrameGenerationVK disable{};
    UNIT_TEST_CHECK(ffxConfigure(&test.context, &disable.header) == FFX_API_RETURN_OK);
    test.forbidPresentPoolAllocation = true;
    UNIT_TEST_CHECK(!test.Render(0.0f, false, false));
    UNIT_TEST_CHECK(test.presentResult == VK_ERROR_OUT_OF_POOL_MEMORY);
    test.forbidPresentPoolAllocation = false;

    VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence           fence = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(vkCreateFence(test.vk.device, &fenceInfo, nullptr, &fence) == VK_SUCCESS);
    uint32_t       index    = 0;
    const VkResult acquired = test.runtime->acquireNextImage(test.vk.device, test.swapchain, UINT64_MAX, VK_NULL_HANDLE, fence, &index, LayerFixture::Acquire);
    const VkResult idle     = test.runtime->waitDeviceIdle(test.vk.device, vkDeviceWaitIdle);
    vkDestroyFence(test.vk.device, fence, nullptr);
    UNIT_TEST_CHECK(idle == VK_SUCCESS);
    UNIT_TEST_CHECK(acquired == VK_ERROR_OUT_OF_POOL_MEMORY);
    return true;
}

UNIT_TEST_CASE(layer, direct_output_results)
{
    LayerFixture test;
    if (!test.Initialize())
    {
        if (test.skipped)
            return true;
        UNIT_TEST_FAIL(test.error.empty() ? "Layer fixture initialization failed" : "Layer fixture: " + test.error);
    }
    ffx::QueryDescLayerDirectOutputVK output{};
    output.width = output.height = imageSize;
    UNIT_TEST_CHECK(ffxQuery(&test.context, &output.header) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(output.status == FFX_API_LAYER_OUTPUT_READY_VK && output.output.resource);
    const auto firstOutput = output.output;
    UNIT_TEST_CHECK(firstOutput.state == FFX_RESOURCE_STATE_GENERIC_UAV);
    UNIT_TEST_CHECK(firstOutput.description.type == FFX_RESOURCE_TYPE_TEXTURE2D);
    UNIT_TEST_CHECK(firstOutput.description.format == FFX_SURFACE_FORMAT_R8G8B8A8_UNORM);
    UNIT_TEST_CHECK(firstOutput.description.width == imageSize && firstOutput.description.height == imageSize);
    UNIT_TEST_CHECK(firstOutput.description.flags & FFX_RESOURCE_FLAGS_UNDEFINED);

    for (const VkExtent2D extent :
         {VkExtent2D{0, imageSize}, VkExtent2D{imageSize, 0}, VkExtent2D{imageSize + 1, imageSize}, VkExtent2D{imageSize, imageSize + 1}})
    {
        output.width  = extent.width;
        output.height = extent.height;
        output.output = firstOutput;
        UNIT_TEST_CHECK(ffxQuery(&test.context, &output.header) == FFX_API_RETURN_OK);
        UNIT_TEST_CHECK(output.status == FFX_API_LAYER_OUTPUT_UNAVAILABLE_VK);
        UNIT_TEST_CHECK(!output.output.resource && output.output.description.width == 0 && output.output.state == 0);
    }
    output.width = output.height = imageSize;
    output.output                = firstOutput;
    test.counterResult           = VK_ERROR_DEVICE_LOST;
    const auto failedQuery       = ffxQuery(&test.context, &output.header);
    test.counterResult           = VK_SUCCESS;
    UNIT_TEST_CHECK(failedQuery == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
    UNIT_TEST_CHECK(output.status == FFX_API_LAYER_OUTPUT_UNAVAILABLE_VK && !output.output.resource);

    for (const bool direct : {true, false, true})
    {
        if (direct)
        {
            UNIT_TEST_CHECK(ffxQuery(&test.context, &output.header) == FFX_API_RETURN_OK);
            UNIT_TEST_CHECK(output.status == FFX_API_LAYER_OUTPUT_READY_VK && output.output.resource == firstOutput.resource);
            unit_test::vk::Image image{};
            // READY validates the resource type; the SDK retains ownership of this borrowed image.
            image.image             = reinterpret_cast<VkImage>(output.output.resource);
            image.createInfo.format = imageFormat;
            UNIT_TEST_CHECK(unit_test::vk::ClearImage(test.vk, image, {1.0f, 0.0f, 0.0f, 1.0f}, &test.error));
        }
        UNIT_TEST_CHECK(test.Render(0.0f, false, true, false, 2));
        UNIT_TEST_CHECK(test.pixels.size() == 2);
        for (size_t frame = 0; frame < test.pixels.size(); ++frame)
        {
            const std::array<float, 3> expected = direct && frame == 0 ? std::array<float, 3>{1.0f, 0.0f, 0.0f} : std::array<float, 3>{0.2f, 0.4f, 0.6f};
            const auto&                pixels   = test.pixels[frame];
            UNIT_TEST_CHECK(pixels.size() == imageSize * imageSize * 4);
            for (size_t pixel = 0; pixel < pixels.size(); pixel += 4)
            {
                for (size_t channel = 0; channel < expected.size(); ++channel)
                    UNIT_TEST_CHECK(std::abs(static_cast<int>(pixels[pixel + channel]) - static_cast<int>(std::lround(255.0f * expected[channel]))) <= 2);
                UNIT_TEST_CHECK(pixels[pixel + 3] == 255);
            }
        }
        if (!direct)
        {
            output.output        = firstOutput;
            test.counterZero     = true;
            const auto busyQuery = ffxQuery(&test.context, &output.header);
            test.counterZero     = false;
            UNIT_TEST_CHECK(busyQuery == FFX_API_RETURN_OK && output.status == FFX_API_LAYER_OUTPUT_BUSY_VK);
            UNIT_TEST_CHECK(!output.output.resource && output.output.description.width == 0 && output.output.state == 0);
        }
    }
    return true;
}

// Configure pacing through the public FFX API before and after mocked device creation.
// Startup 0/1 succeeds; invalid values, non-null pNext and changes after device creation return ERROR_PARAMETER.
// Enabling must attempt FI setup; its deliberate failure must not unlock configuration. GPU output and pacing quality are not tested.
UNIT_TEST_CASE(layer, pacing_enable_configuration)
{
    PacingFixture test;
    UNIT_TEST_CHECK(test.Initialize());
    ffx::ConfigureDescLayerPacingEnableVK pacing{};
    pacing.pacingEnabled = 2;
    UNIT_TEST_CHECK(ffxConfigure(&test.context, &pacing.header) == FFX_API_RETURN_ERROR_PARAMETER);
    pacing.pacingEnabled = 1;
    pacing.header.pNext  = &pacing.header;
    UNIT_TEST_CHECK(ffxConfigure(&test.context, &pacing.header) == FFX_API_RETURN_ERROR_PARAMETER);
    pacing.header.pNext = nullptr;
    UNIT_TEST_CHECK(ffxConfigure(&test.context, &pacing.header) == FFX_API_RETURN_OK);
    pacing.pacingEnabled = 0;
    UNIT_TEST_CHECK(ffxConfigure(&test.context, &pacing.header) == FFX_API_RETURN_OK);
    pacing.pacingEnabled = 1;
    UNIT_TEST_CHECK(ffxConfigure(&test.context, &pacing.header) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(test.Create());
    // This mock omits FI-required Vulkan functions: enabling must attempt setup,
    // while the failed initialization must not turn a later setter into runtime switching.
    UNIT_TEST_CHECK(test.fiSetupRequested && test.queueRequests != 0);
    pacing.pacingEnabled = 0;
    UNIT_TEST_CHECK(ffxConfigure(&test.context, &pacing.header) == FFX_API_RETURN_ERROR_PARAMETER);
    return true;
}

// Validate flags and image publication without an active swapchain.
// Policy-only and clear updates ignore image metadata; non-null images require active FI.
UNIT_TEST_CASE(layer, input_flags_validation)
{
    UNIT_TEST_CHECK(LoadLayerModule());
    ffxContext                   context = nullptr;
    ffx::QueryDescLayerContextVK query{};
    query.layerModule = LoadLayerModule();
    query.pOutContext = &context;
    UNIT_TEST_CHECK(ffxQuery(nullptr, &query.header) == FFX_API_RETURN_OK);
    ffx::ConfigureDescLayerInputVK input{};
    input.flags = FFX_API_LAYER_INPUT_UI_VK | FFX_API_LAYER_INPUT_UI_PREMUL_VK;
    UNIT_TEST_CHECK(ffxConfigure(&context, &input.header) == FFX_API_RETURN_OK);
    constexpr uint32_t unsupportedInputFlag = 1u << 31;
    input.flags |= unsupportedInputFlag;
    UNIT_TEST_CHECK(ffxConfigure(&context, &input.header) == FFX_API_RETURN_ERROR_PARAMETER);

    input.flags          = FFX_API_LAYER_INPUT_REAL_FRAME_UI_VK | FFX_API_LAYER_INPUT_UI_PREMUL_VK;
    input.realFrameHasUi = 1;
    input.generatedImage = reinterpret_cast<VkImage>(&context);
    input.uiImage        = input.generatedImage;
    input.uiFormat       = VK_FORMAT_MAX_ENUM;
    UNIT_TEST_CHECK(ffxConfigure(&context, &input.header) == FFX_API_RETURN_OK);

    input.flags          = FFX_API_LAYER_INPUT_UI_VK | FFX_API_LAYER_INPUT_GENERATED_VK | FFX_API_LAYER_INPUT_UI_PREMUL_VK;
    input.generatedImage = input.uiImage = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(ffxConfigure(&context, &input.header) == FFX_API_RETURN_OK);

    input.generatedImage = reinterpret_cast<VkImage>(&context);
    input.uiImage        = input.generatedImage;
    input.uiFormat       = imageFormat;
    input.width = input.height = imageSize;
    for (const uint32_t flag : {FFX_API_LAYER_INPUT_UI_VK, FFX_API_LAYER_INPUT_GENERATED_VK})
    {
        input.flags = flag;
        UNIT_TEST_CHECK(ffxConfigure(&context, &input.header) == FFX_API_RETURN_ERROR_PARAMETER);
    }
    return true;
}

// Rejected metadata must leave the saved images, alpha mode and real-frame policy unchanged.
// Read back both outputs without republishing input, then verify that null-image clears still work.
UNIT_TEST_CASE(layer, input_metadata_validation)
{
    LayerFixture test;
    if (!test.Initialize())
    {
        if (test.skipped)
            return true;
        UNIT_TEST_FAIL(test.error.empty() ? "Layer fixture initialization failed" : "Layer fixture: " + test.error);
    }
    UNIT_TEST_CHECK(test.Render(0.5f, false, true, false, 2));
    ffx::ConfigureDescLayerInputVK input{};
    input.flags          = FFX_API_LAYER_INPUT_GENERATED_VK;
    input.generatedImage = test.ui.image;
    input.uiFormat       = VK_FORMAT_MAX_ENUM;
    input.width = input.height = imageSize;
    UNIT_TEST_CHECK(ffxConfigure(&test.context, &input.header) == FFX_API_RETURN_OK);
    input.generatedImage = VK_NULL_HANDLE;
    input.width = input.height = 0;
    UNIT_TEST_CHECK(ffxConfigure(&test.context, &input.header) == FFX_API_RETURN_OK);
    input.generatedImage = test.generated.image;
    input.width = input.height = imageSize;
    UNIT_TEST_CHECK(ffxConfigure(&test.context, &input.header) == FFX_API_RETURN_OK);

    input.flags = FFX_API_LAYER_INPUT_UI_VK | FFX_API_LAYER_INPUT_GENERATED_VK | FFX_API_LAYER_INPUT_REAL_FRAME_UI_VK | FFX_API_LAYER_INPUT_UI_PREMUL_VK;
    input.generatedImage = input.uiImage = test.ui.image;
    input.realFrameHasUi                 = 1;
    input.width = input.height      = imageSize;
    const VkFormat invalidFormats[] = {
        VK_FORMAT_UNDEFINED,
        VK_FORMAT_R8G8B8A8_SRGB,
        VK_FORMAT_B8G8R8A8_SRGB,
        VK_FORMAT_D32_SFLOAT,
        VK_FORMAT_R32_UINT,
        VK_FORMAT_B10G11R11_UFLOAT_PACK32,
        VK_FORMAT_BC1_RGBA_UNORM_BLOCK,
        VK_FORMAT_MAX_ENUM,
    };
    for (const VkFormat invalidFormat : invalidFormats)
    {
        input.uiFormat = invalidFormat;
        UNIT_TEST_CHECK(ffxConfigure(&test.context, &input.header) == FFX_API_RETURN_ERROR_PARAMETER);
    }

    input.uiFormat                    = imageFormat;
    const VkExtent2D invalidExtents[] = {{0, imageSize}, {imageSize, 0}, {imageSize + 1, imageSize}, {imageSize, imageSize + 1}};
    for (const uint32_t imageFlag : {FFX_API_LAYER_INPUT_UI_VK, FFX_API_LAYER_INPUT_GENERATED_VK})
    {
        input.flags = imageFlag | FFX_API_LAYER_INPUT_REAL_FRAME_UI_VK | FFX_API_LAYER_INPUT_UI_PREMUL_VK;
        for (const auto& extent : invalidExtents)
        {
            std::printf("Layer input: reject flags=%u extent=%ux%u\n", input.flags, extent.width, extent.height);
            input.width  = extent.width;
            input.height = extent.height;
            UNIT_TEST_CHECK(ffxConfigure(&test.context, &input.header) == FFX_API_RETURN_ERROR_PARAMETER);
        }
    }

    for (const bool clear : {false, true})
    {
        if (clear)
        {
            input          = {};
            input.flags    = FFX_API_LAYER_INPUT_UI_VK | FFX_API_LAYER_INPUT_GENERATED_VK | FFX_API_LAYER_INPUT_UI_PREMUL_VK;
            input.uiFormat = VK_FORMAT_MAX_ENUM;
            UNIT_TEST_CHECK(ffxConfigure(&test.context, &input.header) == FFX_API_RETURN_OK);
        }
        const size_t expectedPresents = clear ? 1u : 2u;
        UNIT_TEST_CHECK(test.Render(0.5f, false, false, false, expectedPresents));
        UNIT_TEST_CHECK(test.pixels.size() == expectedPresents);
        const std::array<float, 3> expected = clear ? std::array<float, 3>{0.2f, 0.4f, 0.6f} : std::array<float, 3>{0.5f, 0.3f, 0.5f};
        for (const auto& pixels : test.pixels)
        {
            UNIT_TEST_CHECK(pixels.size() == imageSize * imageSize * 4);
            for (size_t pixel = 0; pixel < pixels.size(); pixel += 4)
            {
                for (size_t channel = 0; channel < expected.size(); ++channel)
                    UNIT_TEST_CHECK(std::abs(static_cast<int>(pixels[pixel + channel]) - static_cast<int>(std::lround(255.0f * expected[channel]))) <= 2);
                UNIT_TEST_CHECK(pixels[pixel + 3] == 255);
            }
        }
    }

    const VkFormat supportedFormats[] = {
        VK_FORMAT_R8G8B8A8_UNORM,
        VK_FORMAT_B8G8R8A8_UNORM,
        VK_FORMAT_A2B10G10R10_UNORM_PACK32,
        VK_FORMAT_R16G16B16A16_SFLOAT,
    };
    input         = {};
    input.flags   = FFX_API_LAYER_INPUT_UI_VK;
    input.uiImage = test.ui.image;
    input.width = input.height = imageSize;
    for (const VkFormat supportedFormat : supportedFormats)
    {
        input.uiFormat = supportedFormat;
        UNIT_TEST_CHECK(ffxConfigure(&test.context, &input.header) == FFX_API_RETURN_OK);
    }
    input         = {};
    input.flags   = FFX_API_LAYER_INPUT_UI_VK;
    input.uiImage = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(ffxConfigure(&test.context, &input.header) == FFX_API_RETURN_OK);
    return true;
}

// Verify that FI swapchain presentation only dispatches interpolation when a valid one-shot generated output
// (DirectOutput or local generatedImage) is provided for the current frame, and otherwise presents only the
// rendered frame within the FI pipeline without copying the real backbuffer into an interpolation slot.
UNIT_TEST_CASE(layer, generated_output_validity)
{
    constexpr std::array<float, 3> realRgb  = {0.1f, 0.2f, 0.8f};
    constexpr std::array<float, 3> localRgb = {0.1f, 0.8f, 0.2f};
    constexpr std::array<float, 3> dirRgb   = {0.9f, 0.1f, 0.1f};

    auto verifyFrameColor = [](const std::vector<uint8_t>& framePixels, const std::array<float, 3>& expected) -> bool {
        if (framePixels.size() != imageSize * imageSize * 4)
            return false;
        for (size_t pixel = 0; pixel < framePixels.size(); pixel += 4)
        {
            for (size_t channel = 0; channel < expected.size(); ++channel)
            {
                if (std::abs(static_cast<int>(framePixels[pixel + channel]) - static_cast<int>(std::lround(255.0f * expected[channel]))) > 2)
                    return false;
            }
            if (framePixels[pixel + 3] != 255)
                return false;
        }
        return true;
    };

    {
        LayerFixture test;
        if (!test.Initialize())
        {
            if (test.skipped)
                return true;
            UNIT_TEST_FAIL(test.error.empty() ? "Layer fixture initialization failed" : "Layer fixture: " + test.error);
        }
        test.backgroundColor = {0.1f, 0.2f, 0.8f, 1.0f};
        test.generatedColor  = {0.1f, 0.8f, 0.2f, 1.0f};

        // 1. Startup frames with FG enabled but no generated output must present 1 real frame without copying presentColor.
        for (int i = 0; i < 2; ++i)
        {
            UNIT_TEST_CHECK(test.Render(0.0f, false, false, false, 1));
            UNIT_TEST_CHECK(test.pixels.size() == 1);
            UNIT_TEST_CHECK(verifyFrameColor(test.pixels[0], realRgb));
            UNIT_TEST_CHECK(test.generatedCopyCount == 0 && test.realFrameToInterpCopyCount == 0);
        }

        // 2. First and subsequent valid local generated frames after startup passthrough must present 2 frames (generated + real).
        for (int i = 0; i < 2; ++i)
        {
            UNIT_TEST_CHECK(test.Render(0.0f, false, true, false, 2));
            UNIT_TEST_CHECK(test.pixels.size() == 2);
            UNIT_TEST_CHECK(verifyFrameColor(test.pixels[0], localRgb));
            UNIT_TEST_CHECK(verifyFrameColor(test.pixels[1], realRgb));
            UNIT_TEST_CHECK(test.generatedCopyCount == 1 && test.realFrameToInterpCopyCount == 0);
        }

        // 3. One-shot consumption and mid-stream fallback/recovery: a frame without republished output presents 1 real frame,
        // and the next frame with valid local output immediately recovers to 2-frame presentation.
        UNIT_TEST_CHECK(test.Render(0.0f, false, false, false, 1));
        UNIT_TEST_CHECK(test.pixels.size() == 1);
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[0], realRgb));
        UNIT_TEST_CHECK(test.generatedCopyCount == 0 && test.realFrameToInterpCopyCount == 0);

        UNIT_TEST_CHECK(test.Render(0.0f, false, true, false, 2));
        UNIT_TEST_CHECK(test.pixels.size() == 2);
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[0], localRgb));
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[1], realRgb));
        UNIT_TEST_CHECK(test.generatedCopyCount == 1 && test.realFrameToInterpCopyCount == 0);

        // 4. Shared-state defense-in-depth: invalid handle or mismatched extent with bInterpolatedReady=true must fall back to 1 real frame.
        auto* sharedState = static_cast<NGLayerSharedState*>(test.runtime->getState(NGLayerSharedStateLayout, sizeof(NGLayerSharedState)));
        UNIT_TEST_CHECK(sharedState != nullptr);
        sharedState->interpolatedVkImage = VK_NULL_HANDLE;
        sharedState->imageWidth          = imageSize;
        sharedState->imageHeight         = imageSize;
        sharedState->bInterpolatedReady.store(true, std::memory_order_release);
        UNIT_TEST_CHECK(test.Render(0.0f, false, false, false, 1));
        UNIT_TEST_CHECK(test.pixels.size() == 1);
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[0], realRgb));
        UNIT_TEST_CHECK(test.generatedCopyCount == 0 && test.realFrameToInterpCopyCount == 0);

        sharedState->interpolatedVkImage = test.generated.image;
        sharedState->imageWidth          = imageSize + 1;
        sharedState->imageHeight         = imageSize;
        sharedState->bInterpolatedReady.store(true, std::memory_order_release);
        UNIT_TEST_CHECK(test.Render(0.0f, false, false, false, 1));
        UNIT_TEST_CHECK(test.pixels.size() == 1);
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[0], realRgb));
        UNIT_TEST_CHECK(test.generatedCopyCount == 0 && test.realFrameToInterpCopyCount == 0);

        // 5. Valid DirectOutput with bInterpolatedReady==false presents 2 frames (direct + real) with zero local copy, and is consumed once.
        ffx::QueryDescLayerDirectOutputVK directQuery{};
        directQuery.width = directQuery.height = imageSize;
        UNIT_TEST_CHECK(ffxQuery(&test.context, &directQuery.header) == FFX_API_RETURN_OK);
        UNIT_TEST_CHECK(directQuery.status == FFX_API_LAYER_OUTPUT_READY_VK && directQuery.output.resource);
        {
            unit_test::vk::Image directImg{};
            directImg.image             = reinterpret_cast<VkImage>(directQuery.output.resource);
            directImg.createInfo.format = imageFormat;
            UNIT_TEST_CHECK(unit_test::vk::ClearImage(test.vk, directImg, {0.9f, 0.1f, 0.1f, 1.0f}, &test.error));
        }
        UNIT_TEST_CHECK(test.Render(0.0f, false, false, false, 2));
        UNIT_TEST_CHECK(test.pixels.size() == 2);
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[0], dirRgb));
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[1], realRgb));
        UNIT_TEST_CHECK(test.generatedCopyCount == 0 && test.realFrameToInterpCopyCount == 0);

        UNIT_TEST_CHECK(test.Render(0.0f, false, false, false, 1));
        UNIT_TEST_CHECK(test.pixels.size() == 1);
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[0], realRgb));
        UNIT_TEST_CHECK(test.generatedCopyCount == 0 && test.realFrameToInterpCopyCount == 0);

        // 6. When both DirectOutput and local generatedImage are ready on the same frame, DirectOutput wins without copying local generatedImage,
        // and the local generatedImage is also consumed so the following frame does not reuse it.
        UNIT_TEST_CHECK(ffxQuery(&test.context, &directQuery.header) == FFX_API_RETURN_OK && directQuery.status == FFX_API_LAYER_OUTPUT_READY_VK);
        {
            unit_test::vk::Image directImg{};
            directImg.image             = reinterpret_cast<VkImage>(directQuery.output.resource);
            directImg.createInfo.format = imageFormat;
            UNIT_TEST_CHECK(unit_test::vk::ClearImage(test.vk, directImg, {0.9f, 0.1f, 0.1f, 1.0f}, &test.error));
        }
        UNIT_TEST_CHECK(test.Render(0.0f, false, true, false, 2));
        UNIT_TEST_CHECK(test.pixels.size() == 2);
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[0], dirRgb));
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[1], realRgb));
        UNIT_TEST_CHECK(test.generatedCopyCount == 0 && test.realFrameToInterpCopyCount == 0);

        UNIT_TEST_CHECK(test.Render(0.0f, false, false, false, 1));
        UNIT_TEST_CHECK(test.pixels.size() == 1);
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[0], realRgb));
        UNIT_TEST_CHECK(test.generatedCopyCount == 0 && test.realFrameToInterpCopyCount == 0);

        // 7. Disarmed DirectOutput falls back to 1 real frame when no local output is ready, or to 2 frames (local + real) when local output is ready.
        UNIT_TEST_CHECK(ffxQuery(&test.context, &directQuery.header) == FFX_API_RETURN_OK && directQuery.status == FFX_API_LAYER_OUTPUT_READY_VK);
        const auto disarmedDirectImage = reinterpret_cast<VkImage>(directQuery.output.resource);
        directQuery.width              = imageSize + 1;
        UNIT_TEST_CHECK(ffxQuery(&test.context, &directQuery.header) == FFX_API_RETURN_OK && directQuery.status == FFX_API_LAYER_OUTPUT_UNAVAILABLE_VK);
        directQuery.width = imageSize;
        UNIT_TEST_CHECK(test.Render(0.0f, false, false, false, 1));
        UNIT_TEST_CHECK(test.pixels.size() == 1);
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[0], realRgb));
        UNIT_TEST_CHECK(test.generatedCopyCount == 0 && test.realFrameToInterpCopyCount == 0);

        // Passing an FI-owned output image as a local generatedImage must fail Dispatch cleanly
        // and fall back to presenting 1 real frame without corrupting semaphore timelines.
        {
            ffx::ConfigureDescLayerInputVK selfInput{};
            selfInput.flags          = FFX_API_LAYER_INPUT_GENERATED_VK;
            selfInput.generatedImage = disarmedDirectImage;
            selfInput.width          = imageSize;
            selfInput.height         = imageSize;
            UNIT_TEST_CHECK(ffxConfigure(&test.context, &selfInput.header) == FFX_API_RETURN_OK);
        }
        UNIT_TEST_CHECK(test.Render(0.0f, false, false, false, 1));
        UNIT_TEST_CHECK(test.pixels.size() == 1);
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[0], realRgb));
        UNIT_TEST_CHECK(test.generatedCopyCount == 0 && test.realFrameToInterpCopyCount == 0);

        UNIT_TEST_CHECK(ffxQuery(&test.context, &directQuery.header) == FFX_API_RETURN_OK && directQuery.status == FFX_API_LAYER_OUTPUT_READY_VK);
        directQuery.width = imageSize + 1;
        UNIT_TEST_CHECK(ffxQuery(&test.context, &directQuery.header) == FFX_API_RETURN_OK && directQuery.status == FFX_API_LAYER_OUTPUT_UNAVAILABLE_VK);
        directQuery.width = imageSize;
        UNIT_TEST_CHECK(test.Render(0.0f, false, true, false, 2));
        UNIT_TEST_CHECK(test.pixels.size() == 2);
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[0], localRgb));
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[1], realRgb));
        UNIT_TEST_CHECK(test.generatedCopyCount == 1 && test.realFrameToInterpCopyCount == 0);

        // 8. Disabling and re-enabling FG clears pending local/direct outputs so they cannot resurrect after re-enable.
        UNIT_TEST_CHECK(ffxQuery(&test.context, &directQuery.header) == FFX_API_RETURN_OK && directQuery.status == FFX_API_LAYER_OUTPUT_READY_VK);
        {
            ffx::ConfigureDescLayerInputVK input{};
            input.flags          = FFX_API_LAYER_INPUT_GENERATED_VK;
            input.generatedImage = test.generated.image;
            input.width          = imageSize;
            input.height         = imageSize;
            UNIT_TEST_CHECK(ffxConfigure(&test.context, &input.header) == FFX_API_RETURN_OK);
        }
        ffx::ConfigureDescLayerFrameGenerationVK fgConfig{};
        fgConfig.frameGenerationEnabled = 0;
        UNIT_TEST_CHECK(ffxConfigure(&test.context, &fgConfig.header) == FFX_API_RETURN_OK);
        UNIT_TEST_CHECK(test.Render(0.0f, false, false, false, 1));
        UNIT_TEST_CHECK(test.pixels.size() == 1);
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[0], realRgb));

        fgConfig.frameGenerationEnabled = 1;
        UNIT_TEST_CHECK(ffxConfigure(&test.context, &fgConfig.header) == FFX_API_RETURN_OK);
        UNIT_TEST_CHECK(test.Render(0.0f, false, false, false, 1));
        UNIT_TEST_CHECK(test.pixels.size() == 1);
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[0], realRgb));
        UNIT_TEST_CHECK(test.generatedCopyCount == 0 && test.realFrameToInterpCopyCount == 0);

        // 9. Swapchain recreation (oldSwapchain) clears pending local/direct outputs and resumes cleanly when new output is provided.
        UNIT_TEST_CHECK(ffxQuery(&test.context, &directQuery.header) == FFX_API_RETURN_OK && directQuery.status == FFX_API_LAYER_OUTPUT_READY_VK);
        {
            ffx::ConfigureDescLayerInputVK input{};
            input.flags          = FFX_API_LAYER_INPUT_GENERATED_VK;
            input.generatedImage = test.generated.image;
            input.width          = imageSize;
            input.height         = imageSize;
            UNIT_TEST_CHECK(ffxConfigure(&test.context, &input.header) == FFX_API_RETURN_OK);
        }
        constexpr VkImageUsageFlags usage =
            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        VkSwapchainCreateInfoKHR create{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        create.minImageCount    = imageCount;
        create.imageFormat      = imageFormat;
        create.imageColorSpace  = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        create.imageExtent      = {imageSize, imageSize};
        create.imageArrayLayers = 1;
        create.imageUsage       = usage;
        create.preTransform     = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        create.compositeAlpha   = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        create.presentMode      = VK_PRESENT_MODE_IMMEDIATE_KHR;
        create.oldSwapchain     = test.swapchain;
        NGFiSwapchainCreate wsi{};
        wsi.queues = {test.vk.device, test.vk.physicalDevice, test.vk.queue, test.vk.queueFamilyIndex, test.presentQueue, test.vk.queueFamilyIndex};
        wsi.create = LayerFixture::Create;
        wsi.surfaceCapabilities     = LayerFixture::SurfaceCapabilities;
        VkSwapchainKHR newSwapchain = VK_NULL_HANDLE;
        UNIT_TEST_CHECK(test.runtime->createSwapchain(test.vk.device, &create, nullptr, &newSwapchain, &wsi) == VK_SUCCESS);
        test.runtime->destroySwapchain(test.vk.device, test.swapchain, nullptr, LayerFixture::Destroy);
        test.swapchain = newSwapchain;

        UNIT_TEST_CHECK(test.Render(0.0f, false, false, false, 1));
        UNIT_TEST_CHECK(test.pixels.size() == 1);
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[0], realRgb));
        UNIT_TEST_CHECK(test.generatedCopyCount == 0 && test.realFrameToInterpCopyCount == 0);

        UNIT_TEST_CHECK(test.Render(0.0f, false, true, false, 2));
        UNIT_TEST_CHECK(test.pixels.size() == 2);
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[0], localRgb));
        UNIT_TEST_CHECK(verifyFrameColor(test.pixels[1], realRgb));
        UNIT_TEST_CHECK(test.generatedCopyCount == 1 && test.realFrameToInterpCopyCount == 0);
    }

    // Cross-queue fallback-then-recovery: when presentQueue is in a separate transfer-only family,
    // omitting generated output for 2 frames must preserve ownedByPresentQueue on both interpolationOutputs[0..1]
    // so subsequent interpolated frames still record present->game queue-family reacquire barriers.
    {
        LayerFixture crossQueueTest;
        if (crossQueueTest.Initialize(/*useTransferOnlyPresentFamily=*/true))
        {
            crossQueueTest.backgroundColor = {0.1f, 0.2f, 0.8f, 1.0f};
            crossQueueTest.generatedColor  = {0.1f, 0.8f, 0.2f, 1.0f};
            for (uint32_t frame = 0; frame < 2; ++frame)
                UNIT_TEST_CHECK(crossQueueTest.Render(0.0f, false, true, false, 2));
            for (uint32_t frame = 0; frame < 2; ++frame)
            {
                UNIT_TEST_CHECK(crossQueueTest.Render(0.0f, false, false, false, 1));
                UNIT_TEST_CHECK(crossQueueTest.pixels.size() == 1);
                UNIT_TEST_CHECK(verifyFrameColor(crossQueueTest.pixels[0], realRgb));
            }
            crossQueueTest.presentToGameReacquireBarrierCount.store(0, std::memory_order_relaxed);
            for (uint32_t frame = 0; frame < 2; ++frame)
            {
                UNIT_TEST_CHECK(crossQueueTest.Render(0.0f, false, true, false, 2));
                UNIT_TEST_CHECK(crossQueueTest.pixels.size() == 2);
                UNIT_TEST_CHECK(verifyFrameColor(crossQueueTest.pixels[0], localRgb));
                UNIT_TEST_CHECK(verifyFrameColor(crossQueueTest.pixels[1], realRgb));
            }
            // 2 real swapbuffers + 2 interpolationOutputs reacquired across the 2 recovery frames -> 4 present->game reacquire barriers.
            UNIT_TEST_CHECK(crossQueueTest.presentToGameReacquireBarrierCount.load(std::memory_order_relaxed) == 4u);
        }
    }
    return true;
}

// Publish straight and premultiplied UI through the Layer API and read back real GPU composition.
// Matching encodings must both produce background * (1 - alpha) + foreground * alpha, with opaque output.
// Alpha 0/0.5/1 covers transparent, blended and opaque UI; WSI is offscreen, so display timing is not tested.
UNIT_TEST_CASE(layer, ui_alpha_composition)
{
    LayerFixture test;
    if (!test.Initialize())
    {
        if (test.skipped)
            return true;
        UNIT_TEST_FAIL(test.error.empty() ? "Layer fixture initialization failed" : "Layer fixture: " + test.error);
    }
    constexpr std::array<float, 3> background = {0.2f, 0.4f, 0.6f};
    constexpr std::array<float, 3> foreground = {0.8f, 0.2f, 0.4f};
    for (const float alpha : {0.5f, 0.0f, 1.0f})
    {
        // Reuse the same context to prove that a straight update clears the preceding premul mode.
        for (const bool premultiplied : {false, true, false})
        {
            std::printf("Layer UI: alpha=%.1f mode=%s\n", alpha, premultiplied ? "premultiplied" : "straight");
            const std::string row = "Layer UI: alpha=" + std::to_string(alpha) + " mode=" + (premultiplied ? "premultiplied" : "straight");
            if (!test.Render(alpha, premultiplied, true, false, 2))
                UNIT_TEST_FAIL(row + ": render/readback failed" + (test.error.empty() ? "" : ": " + test.error));
            UNIT_TEST_CHECK(test.pixels.size() == 2);
            for (const auto& pixels : test.pixels)
            {
                UNIT_TEST_CHECK(pixels.size() == imageSize * imageSize * 4);
                for (size_t pixel = 0; pixel < pixels.size(); pixel += 4)
                {
                    for (size_t channel = 0; channel < 3; ++channel)
                    {
                        const int expected = static_cast<int>(std::lround(255.0f * (background[channel] * (1.0f - alpha) + foreground[channel] * alpha)));
                        // Allow two byte values for input/output UNORM quantization and blend rounding.
                        constexpr int tolerance = 2;
                        if (std::abs(static_cast<int>(pixels[pixel + channel]) - expected) > tolerance)
                        {
                            UNIT_TEST_FAIL(row + ": pixel=" + std::to_string(pixel / 4) + " channel=" + std::to_string(channel) +
                                           " expected=" + std::to_string(expected) + " (+/-" + std::to_string(tolerance) +
                                           "), got=" + std::to_string(pixels[pixel + channel]));
                        }
                    }
                    if (pixels[pixel + 3] != 255)
                        UNIT_TEST_FAIL(row + ": pixel=" + std::to_string(pixel / 4) + " expected alpha=255, got=" + std::to_string(pixels[pixel + 3]));
                }
            }
        }
    }
    return true;
}

UNIT_TEST_CASE(layer, swapchain_min_image_count_bounds)
{
    LayerFixture test;
    if (!test.Initialize())
    {
        if (test.skipped)
            return true;
        UNIT_TEST_FAIL(test.error.empty() ? "Layer fixture initialization failed" : "Layer fixture: " + test.error);
    }
    UNIT_TEST_CHECK(test.lastCreatedMinImageCount == imageCount);

    constexpr VkImageUsageFlags usage =
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VkSwapchainCreateInfoKHR create{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    create.imageFormat      = imageFormat;
    create.imageColorSpace  = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    create.imageExtent      = {imageSize, imageSize};
    create.imageArrayLayers = 1;
    create.imageUsage       = usage;
    create.preTransform     = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    create.compositeAlpha   = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    create.presentMode      = VK_PRESENT_MODE_IMMEDIATE_KHR;
    NGFiSwapchainCreate wsi{};
    wsi.queues              = {test.vk.device, test.vk.physicalDevice, test.vk.queue, test.vk.queueFamilyIndex, test.presentQueue, test.vk.queueFamilyIndex};
    wsi.create              = LayerFixture::Create;
    wsi.surfaceCapabilities = LayerFixture::SurfaceCapabilities;

    for (const uint32_t unsupportedCount : {0u, static_cast<uint32_t>(FFX_FRAME_INTERPOLATION_SWAP_CHAIN_MAX_BUFFER_COUNT) + 1u})
    {
        create.minImageCount       = unsupportedCount;
        create.oldSwapchain        = test.swapchain;
        VkSwapchainKHR passthrough = VK_NULL_HANDLE;
        UNIT_TEST_CHECK(test.runtime->createSwapchain(test.vk.device, &create, nullptr, &passthrough, &wsi) == VK_SUCCESS);
        UNIT_TEST_CHECK(passthrough != VK_NULL_HANDLE);
        test.runtime->destroySwapchain(test.vk.device, test.swapchain, nullptr, LayerFixture::Destroy);
        test.swapchain = passthrough;

        FfxApiLayerStatusVK         status{};
        ffx::QueryDescLayerStatusVK statusQuery{};
        statusQuery.pOutStatus = &status;
        UNIT_TEST_CHECK(ffxQuery(&test.context, &statusQuery.header) == FFX_API_RETURN_OK && status.swapchainId == 0);
    }

    create.minImageCount       = imageCount;
    create.oldSwapchain        = test.swapchain;
    VkSwapchainKHR reenabledSc = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(test.runtime->createSwapchain(test.vk.device, &create, nullptr, &reenabledSc, &wsi) == VK_SUCCESS);
    UNIT_TEST_CHECK(reenabledSc != VK_NULL_HANDLE);
    test.runtime->destroySwapchain(test.vk.device, test.swapchain, nullptr, LayerFixture::Destroy);
    test.swapchain = reenabledSc;
    UNIT_TEST_CHECK(test.lastCreatedMinImageCount == imageCount);
    FfxApiLayerStatusVK         reenabledStatus{};
    ffx::QueryDescLayerStatusVK reenabledQuery{};
    reenabledQuery.pOutStatus = &reenabledStatus;
    UNIT_TEST_CHECK(ffxQuery(&test.context, &reenabledQuery.header) == FFX_API_RETURN_OK && reenabledStatus.swapchainId != 0 &&
                    reenabledStatus.frameGenerationEnabled);
    UNIT_TEST_CHECK(test.Render(0.5f, false, false, false, 1));
    UNIT_TEST_CHECK(test.pixels.size() == 1);
    UNIT_TEST_CHECK(test.Render(0.5f, false, true, false, 2));
    UNIT_TEST_CHECK(test.pixels.size() == 2);
    return true;
}

UNIT_TEST_CASE(layer, swapchain_surface_usage_capabilities)
{
    LayerFixture test;
    if (!test.Initialize())
    {
        if (test.skipped)
            return true;
        UNIT_TEST_FAIL(test.error.empty() ? "Layer fixture initialization failed" : "Layer fixture: " + test.error);
    }

    VkSwapchainCreateInfoKHR create{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    create.minImageCount    = imageCount;
    create.imageFormat      = imageFormat;
    create.imageColorSpace  = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    create.imageExtent      = {imageSize, imageSize};
    create.imageArrayLayers = 1;
    create.imageUsage       = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    create.preTransform     = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    create.compositeAlpha   = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    create.presentMode      = VK_PRESENT_MODE_IMMEDIATE_KHR;

    NGFiSwapchainCreate wsi{};
    wsi.queues = {test.vk.device, test.vk.physicalDevice, test.vk.queue, test.vk.queueFamilyIndex, test.presentQueue, test.vk.queueFamilyIndex};
    wsi.create = LayerFixture::Create;

    auto expectPassthrough = [&](PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR capsFn) {
        wsi.surfaceCapabilities    = capsFn;
        create.oldSwapchain        = test.swapchain;
        VkSwapchainKHR passthrough = VK_NULL_HANDLE;
        UNIT_TEST_CHECK(test.runtime->createSwapchain(test.vk.device, &create, nullptr, &passthrough, &wsi) == VK_SUCCESS);
        UNIT_TEST_CHECK(passthrough != VK_NULL_HANDLE);
        test.runtime->destroySwapchain(test.vk.device, test.swapchain, nullptr, LayerFixture::Destroy);
        test.swapchain = passthrough;

        FfxApiLayerStatusVK         status{};
        ffx::QueryDescLayerStatusVK statusQuery{};
        statusQuery.pOutStatus = &status;
        UNIT_TEST_CHECK(ffxQuery(&test.context, &statusQuery.header) == FFX_API_RETURN_OK && status.swapchainId == 0 &&
                        status.recreationState == FFX_API_LAYER_RECREATION_STATE_INACTIVE);
        return true;
    };

    if (!expectPassthrough(nullptr))
        return false;

    test.surfaceCapabilitiesResult = VK_ERROR_SURFACE_LOST_KHR;
    if (!expectPassthrough(LayerFixture::SurfaceCapabilities))
        return false;
    test.surfaceCapabilitiesResult = VK_SUCCESS;

    for (const VkImageUsageFlags unsupportedUsage :
         {static_cast<VkImageUsageFlags>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT), static_cast<VkImageUsageFlags>(VK_IMAGE_USAGE_TRANSFER_DST_BIT)})
    {
        test.supportedSurfaceUsageFlags = unsupportedUsage;
        if (!expectPassthrough(LayerFixture::SurfaceCapabilities))
            return false;
    }

    test.supportedSurfaceUsageFlags = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    wsi.surfaceCapabilities         = LayerFixture::SurfaceCapabilities;
    create.oldSwapchain             = test.swapchain;
    VkSwapchainKHR reenabledSc      = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(test.runtime->createSwapchain(test.vk.device, &create, nullptr, &reenabledSc, &wsi) == VK_SUCCESS);
    UNIT_TEST_CHECK(reenabledSc != VK_NULL_HANDLE);
    test.runtime->destroySwapchain(test.vk.device, test.swapchain, nullptr, LayerFixture::Destroy);
    test.swapchain = reenabledSc;

    FfxApiLayerStatusVK         reenabledStatus{};
    ffx::QueryDescLayerStatusVK reenabledQuery{};
    reenabledQuery.pOutStatus = &reenabledStatus;
    UNIT_TEST_CHECK(ffxQuery(&test.context, &reenabledQuery.header) == FFX_API_RETURN_OK && reenabledStatus.swapchainId != 0 &&
                    reenabledStatus.frameGenerationEnabled);
    UNIT_TEST_CHECK(test.Render(0.5f, false, false, false, 1));
    UNIT_TEST_CHECK(test.pixels.size() == 1);
    UNIT_TEST_CHECK(test.Render(0.5f, false, true, false, 2));
    UNIT_TEST_CHECK(test.pixels.size() == 2);
    return true;
}

UNIT_TEST_CASE(layer, generated_transfer_src_skips_layout_roundtrip)
{
    LayerFixture fixture;
    if (!fixture.Initialize())
    {
        if (fixture.skipped)
            UNIT_TEST_SKIP(fixture.error);
        UNIT_TEST_FAIL(fixture.error);
    }

    unit_test::vk::Image generated{};
    std::string          imgError;
    UNIT_TEST_CHECK(unit_test::vk::CreateImage2D(fixture.vk,
                                                 imageSize,
                                                 imageSize,
                                                 imageFormat,
                                                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                                 generated,
                                                 &imgError));
    UNIT_TEST_CHECK(unit_test::vk::ClearImage(fixture.vk, generated, {0.2f, 0.7f, 0.3f, 1.0f}, &imgError));

    auto transitionGenerated = [&](VkImageLayout newLayout, VkAccessFlags dstAccess, VkPipelineStageFlags dstStage) -> bool {
        VkCommandBuffer command = VK_NULL_HANDLE;
        if (!unit_test::vk::BeginCommandBuffer(fixture.vk, command, &imgError))
            return false;
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.srcAccessMask       = VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.dstAccessMask       = dstAccess;
        barrier.oldLayout           = generated.layout;
        barrier.newLayout           = newLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image               = generated.image;
        barrier.subresourceRange    = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        if (!unit_test::vk::SubmitCommandBuffer(fixture.vk, command, &imgError))
            return false;
        generated.layout = newLayout;
        return true;
    };

    UNIT_TEST_CHECK(fixture.Render(0.0f, false, false, false, 1));

    fixture.trackedGeneratedImage = generated.image;

    auto checkPresentedFrames = [&]() {
        UNIT_TEST_CHECK(fixture.pixels.size() == 2);
        for (size_t frame = 0; frame < fixture.pixels.size(); ++frame)
        {
            const std::array<int, 4> expected = frame == 0 ? std::array<int, 4>{51, 179, 77, 255} : std::array<int, 4>{51, 102, 153, 255};
            const auto&              pixels   = fixture.pixels[frame];
            UNIT_TEST_CHECK(pixels.size() == imageSize * imageSize * 4);
            for (size_t i = 0; i < pixels.size(); ++i)
                UNIT_TEST_CHECK(std::abs(static_cast<int>(pixels[i]) - expected[i % 4]) <= 1);
        }
        return true;
    };

    // 1. Direct TRANSFER_SRC_OPTIMAL handoff: Layer keeps a same-layout pre-copy visibility barrier
    //    and records 0 layout transitions (and no post-copy barrier) on generatedImage.
    UNIT_TEST_CHECK(transitionGenerated(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT));
    fixture.generatedImageBarrierCount.store(0, std::memory_order_relaxed);
    fixture.generatedImageLayoutTransitionCount.store(0, std::memory_order_relaxed);
    {
        ffx::ConfigureDescLayerInputVK input{};
        input.flags          = FFX_API_LAYER_INPUT_GENERATED_VK | FFX_API_LAYER_INPUT_GENERATED_TRANSFER_SRC_VK;
        input.generatedImage = generated.image;
        input.width          = imageSize;
        input.height         = imageSize;
        UNIT_TEST_CHECK(ffxConfigure(&fixture.context, &input.header) == FFX_API_RETURN_OK);
    }
    UNIT_TEST_CHECK(fixture.Render(0.0f, false, false, false, 2));
    UNIT_TEST_CHECK(checkPresentedFrames());
    UNIT_TEST_CHECK(fixture.generatedImageBarrierCount.load(std::memory_order_relaxed) == 1);
    UNIT_TEST_CHECK(fixture.generatedImageLayoutTransitionCount.load(std::memory_order_relaxed) == 0);

    // 2. Legacy SHADER_READ_ONLY_OPTIMAL handoff (flag omitted): Layer must still record 2 layout transitions (round-trip).
    UNIT_TEST_CHECK(transitionGenerated(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT));
    fixture.generatedImageBarrierCount.store(0, std::memory_order_relaxed);
    fixture.generatedImageLayoutTransitionCount.store(0, std::memory_order_relaxed);
    {
        ffx::ConfigureDescLayerInputVK input{};
        input.flags          = FFX_API_LAYER_INPUT_GENERATED_VK;
        input.generatedImage = generated.image;
        input.width          = imageSize;
        input.height         = imageSize;
        UNIT_TEST_CHECK(ffxConfigure(&fixture.context, &input.header) == FFX_API_RETURN_OK);
    }
    UNIT_TEST_CHECK(fixture.Render(0.0f, false, false, false, 2));
    UNIT_TEST_CHECK(checkPresentedFrames());
    UNIT_TEST_CHECK(fixture.generatedImageBarrierCount.load(std::memory_order_relaxed) == 2);
    UNIT_TEST_CHECK(fixture.generatedImageLayoutTransitionCount.load(std::memory_order_relaxed) == 2);

    fixture.trackedGeneratedImage = VK_NULL_HANDLE;
    vkDeviceWaitIdle(fixture.vk.device);
    unit_test::vk::DestroyImage(fixture.vk, generated);
    return true;
}

UNIT_TEST_CASE(layer, automatic_composition_mode_supports_transfer_only_present_queue)
{
    LayerFixture test;
    if (!test.Initialize(/*useTransferOnlyPresentFamily=*/true, /*enableValidation=*/true))
    {
        if (test.skipped)
            return true;
        UNIT_TEST_FAIL(test.error.empty() ? "Transfer-only Layer fixture initialization failed" : "Transfer-only Layer fixture: " + test.error);
    }
    UNIT_TEST_CHECK(test.vk.validationLayerEnabled && test.debugMessenger != VK_NULL_HANDLE);

    // Create a generated-frame input image with a distinct color from the real backbuffer
    // ({0.2, 0.4, 0.6}) so pixel readback proves NGFiRuntime::Dispatch() copied the generated image.
    unit_test::vk::Image generated{};
    struct GeneratedImageGuard
    {
        unit_test::vk::VulkanContext& vk;
        unit_test::vk::Image&         image;
        ~GeneratedImageGuard()
        {
            unit_test::vk::DestroyImage(vk, image);
        }
    } generatedGuard{test.vk, generated};
    constexpr VkImageUsageFlags generatedUsage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    UNIT_TEST_CHECK(unit_test::vk::CreateImage2D(test.vk, imageSize, imageSize, imageFormat, generatedUsage, generated, &test.error));
    UNIT_TEST_CHECK(unit_test::vk::ClearImage(test.vk, generated, {0.0f, 0.8f, 0.2f, 1.0f}, &test.error));
    {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        UNIT_TEST_CHECK(unit_test::vk::BeginCommandBuffer(test.vk, cmd, &test.error));
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.srcAccessMask       = VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.dstAccessMask       = VK_ACCESS_SHADER_READ_BIT;
        barrier.oldLayout           = generated.layout;
        barrier.newLayout           = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image               = generated.image;
        barrier.subresourceRange    = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        UNIT_TEST_CHECK(unit_test::vk::SubmitCommandBuffer(test.vk, cmd, &test.error));
        generated.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    auto publishInputs = [&]() -> bool {
        ffx::ConfigureDescLayerInputVK input{};
        input.flags          = FFX_API_LAYER_INPUT_UI_VK | FFX_API_LAYER_INPUT_GENERATED_VK;
        input.uiImage        = test.ui.image;
        input.uiFormat       = imageFormat;
        input.generatedImage = generated.image;
        input.width          = imageSize;
        input.height         = imageSize;
        return ffxConfigure(&test.context, &input.header) == FFX_API_RETURN_OK;
    };

    auto verifyFramePixels = [](const std::vector<uint8_t>& framePixels, const std::array<float, 3>& expectedRgb) -> bool {
        if (framePixels.size() != imageSize * imageSize * 4)
            return false;
        constexpr int tolerance = 2;
        for (size_t pixel = 0; pixel < framePixels.size(); pixel += 4)
        {
            for (size_t channel = 0; channel < expectedRgb.size(); ++channel)
            {
                const int expected = static_cast<int>(std::lround(255.0f * expectedRgb[channel]));
                if (std::abs(static_cast<int>(framePixels[pixel + channel]) - expected) > tolerance)
                    return false;
            }
            if (framePixels[pixel + 3] != 255)
                return false;
        }
        return true;
    };

    // Straight-alpha (alpha = 0.5) blend with UI {0.8, 0.2, 0.4}:
    // generated {0.0, 0.8, 0.2} -> {0.4, 0.5, 0.3}; real {0.2, 0.4, 0.6} -> {0.5, 0.3, 0.5}.
    constexpr std::array<float, 3> expectedGeneratedBlended = {0.4f, 0.5f, 0.3f};
    constexpr std::array<float, 3> expectedRealBlended      = {0.5f, 0.3f, 0.5f};
    constexpr std::array<float, 3> expectedRealPassthrough  = {0.2f, 0.4f, 0.6f};

    test.forbidPresentPoolAllocation = true;
    // Run 5 consecutive frames with FG + generatedImage + UI published on every frame so both
    // interpolationOutputs[0..1] and replacementSwapBuffers[0..3] wrap around and are reused.
    for (uint32_t frame = 0; frame < 5; ++frame)
    {
        UNIT_TEST_CHECK(publishInputs());
        UNIT_TEST_CHECK(test.Render(0.5f, false, false, false, 2u));
        UNIT_TEST_CHECK(!test.callbackFailed.load(std::memory_order_relaxed));
        UNIT_TEST_CHECK(test.pixels.size() == 2u);
        UNIT_TEST_CHECK(verifyFramePixels(test.pixels[0], expectedGeneratedBlended));
        UNIT_TEST_CHECK(verifyFramePixels(test.pixels[1], expectedRealBlended));
    }

    // Omit generatedImage for 2 fallback frames while keeping FG + UI active, then resume generatedImage for 2 frames.
    // Both interpolationOutputs[0..1] must retain ownedByPresentQueue across fallback so recovery records reacquire barriers cleanly.
    for (uint32_t frame = 0; frame < 2; ++frame)
    {
        ffx::ConfigureDescLayerInputVK uiOnly{};
        uiOnly.flags    = FFX_API_LAYER_INPUT_UI_VK;
        uiOnly.uiImage  = test.ui.image;
        uiOnly.uiFormat = imageFormat;
        uiOnly.width    = imageSize;
        uiOnly.height   = imageSize;
        UNIT_TEST_CHECK(ffxConfigure(&test.context, &uiOnly.header) == FFX_API_RETURN_OK);
        UNIT_TEST_CHECK(test.Render(0.5f, false, false, false, 1u));
        UNIT_TEST_CHECK(!test.callbackFailed.load(std::memory_order_relaxed));
        UNIT_TEST_CHECK(test.pixels.size() == 1u);
        UNIT_TEST_CHECK(verifyFramePixels(test.pixels[0], expectedRealBlended));
    }
    for (uint32_t frame = 0; frame < 2; ++frame)
    {
        UNIT_TEST_CHECK(publishInputs());
        UNIT_TEST_CHECK(test.Render(0.5f, false, false, false, 2u));
        UNIT_TEST_CHECK(!test.callbackFailed.load(std::memory_order_relaxed));
        UNIT_TEST_CHECK(test.pixels.size() == 2u);
        UNIT_TEST_CHECK(verifyFramePixels(test.pixels[0], expectedGeneratedBlended));
        UNIT_TEST_CHECK(verifyFramePixels(test.pixels[1], expectedRealBlended));
    }

    // Force a real-swapchain acquire failure (VK_TIMEOUT) so the presenter skips display.
    // Ownership must still be returned before timeline semaphores signal reuse on subsequent frames.
    UNIT_TEST_CHECK(publishInputs());
    test.acquireResult = VK_TIMEOUT;
    UNIT_TEST_CHECK(test.Render(0.5f, false, false, /*allowSkippedPresent=*/true));
    UNIT_TEST_CHECK(!test.callbackFailed.load(std::memory_order_relaxed));
    UNIT_TEST_CHECK(test.pixels.empty());
    test.acquireResult = VK_SUCCESS;
    for (uint32_t frame = 0; frame < 4; ++frame)
    {
        UNIT_TEST_CHECK(publishInputs());
        UNIT_TEST_CHECK(test.Render(0.5f, false, false, /*allowSkippedPresent=*/frame == 0, /*expectedPresentCount=*/2u));
        UNIT_TEST_CHECK(!test.callbackFailed.load(std::memory_order_relaxed));
        UNIT_TEST_CHECK(test.pixels.size() == 2u);
        UNIT_TEST_CHECK(verifyFramePixels(test.pixels[0], expectedGeneratedBlended));
        UNIT_TEST_CHECK(verifyFramePixels(test.pixels[1], expectedRealBlended));
    }

    // Clear UI so disabling FG exercises presentPassthrough on the transfer-only present queue.
    test.forbidPresentPoolAllocation = false;
    {
        ffx::ConfigureDescLayerInputVK clearInput{};
        clearInput.flags = FFX_API_LAYER_INPUT_UI_VK | FFX_API_LAYER_INPUT_GENERATED_VK;
        UNIT_TEST_CHECK(ffxConfigure(&test.context, &clearInput.header) == FFX_API_RETURN_OK);
    }
    ffx::ConfigureDescLayerFrameGenerationVK fg{};
    fg.frameGenerationEnabled = 0;
    UNIT_TEST_CHECK(ffxConfigure(&test.context, &fg.header) == FFX_API_RETURN_OK);
    for (uint32_t frame = 0; frame < 2; ++frame)
    {
        UNIT_TEST_CHECK(test.Render(0.5f, false, false, false, /*expectedPresentCount=*/1u));
        UNIT_TEST_CHECK(!test.callbackFailed.load(std::memory_order_relaxed));
        UNIT_TEST_CHECK(test.pixels.size() == 1u);
        UNIT_TEST_CHECK(verifyFramePixels(test.pixels[0], expectedRealPassthrough));
    }

    // Re-enable FG + generatedImage + UI for 2 more frames (with valid external generated output, both frames present generated + real).
    fg.frameGenerationEnabled = 1;
    UNIT_TEST_CHECK(ffxConfigure(&test.context, &fg.header) == FFX_API_RETURN_OK);
    for (uint32_t frame = 0; frame < 2; ++frame)
    {
        UNIT_TEST_CHECK(publishInputs());
        UNIT_TEST_CHECK(test.Render(0.5f, false, false, false, 2u));
        UNIT_TEST_CHECK(!test.callbackFailed.load(std::memory_order_relaxed));
        UNIT_TEST_CHECK(test.pixels.size() == 2u);
        UNIT_TEST_CHECK(verifyFramePixels(test.pixels[0], expectedGeneratedBlended));
        UNIT_TEST_CHECK(verifyFramePixels(test.pixels[1], expectedRealBlended));
    }

    // Direct output must cleanly report unavailable across distinct queue families.
    ffx::QueryDescLayerDirectOutputVK directQuery{};
    directQuery.width  = imageSize;
    directQuery.height = imageSize;
    UNIT_TEST_CHECK(ffxQuery(&test.context, &directQuery.header) == FFX_API_RETURN_OK);
    UNIT_TEST_CHECK(directQuery.status != FFX_API_LAYER_OUTPUT_READY_VK && !directQuery.output.resource);

    // Fail the skipped interpolated frame's ownership return. The real frame must not overtake it.
    const auto acquires        = test.physicalAcquireCount.load();
    test.acquireResult         = VK_TIMEOUT;
    test.failNextPresentSubmit = true;
    UNIT_TEST_CHECK(publishInputs());
    test.Render(0.5f, false, false, true);
    UNIT_TEST_CHECK(test.runtime->waitDeviceIdle(test.vk.device, vkDeviceWaitIdle) == VK_SUCCESS);
    UNIT_TEST_CHECK(!test.failNextPresentSubmit && test.physicalAcquireCount == acquires + 1);
    VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence           fence = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(vkCreateFence(test.vk.device, &fenceInfo, nullptr, &fence) == VK_SUCCESS);
    uint32_t   index         = 0;
    const auto failedAcquire = test.runtime->acquireNextImage(test.vk.device, test.swapchain, UINT64_MAX, VK_NULL_HANDLE, fence, &index, LayerFixture::Acquire);
    vkDestroyFence(test.vk.device, fence, nullptr);
    UNIT_TEST_CHECK(failedAcquire == VK_ERROR_OUT_OF_HOST_MEMORY);

    if (test.validationErrorCount.load(std::memory_order_relaxed) != 0)
    {
        std::string msg = "Vulkan validation reported " + std::to_string(test.validationErrorCount.load(std::memory_order_relaxed)) + " error(s)";
        if (!test.validationErrors.empty())
            msg += ": " + test.validationErrors.front();
        UNIT_TEST_FAIL(msg);
    }
    return true;
}

UNIT_TEST_CASE(layer, multi_retired_swapchains_preserve_tombstones_and_unique_handles)
{
    LayerFixture test;
    if (!test.Initialize())
    {
        if (test.skipped)
            return true;
        UNIT_TEST_FAIL(test.error);
    }

    auto querySwapchainId = [&]() -> uintptr_t {
        FfxApiLayerStatusVK         status{};
        ffx::QueryDescLayerStatusVK query{};
        query.pOutStatus = &status;
        return ffxQuery(&test.context, &query.header) == FFX_API_RETURN_OK ? status.swapchainId : 0;
    };

    const VkSwapchainKHR swapchainA = test.swapchain;
    const uintptr_t      idA        = querySwapchainId();
    UNIT_TEST_CHECK(swapchainA != VK_NULL_HANDLE && idA != 0);

    VkSwapchainCreateInfoKHR create{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    create.minImageCount    = imageCount;
    create.imageFormat      = imageFormat;
    create.imageColorSpace  = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    create.imageExtent      = {imageSize, imageSize};
    create.imageArrayLayers = 1;
    create.imageUsage       = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    create.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    create.preTransform     = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    create.compositeAlpha   = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    create.presentMode      = VK_PRESENT_MODE_FIFO_KHR;
    create.clipped          = VK_TRUE;

    NGFiSwapchainCreate wsi{};
    wsi.queues              = {test.vk.device, test.vk.physicalDevice, test.vk.queue, test.vk.queueFamilyIndex, test.presentQueue, test.vk.queueFamilyIndex};
    wsi.create              = LayerFixture::Create;
    wsi.surfaceCapabilities = LayerFixture::SurfaceCapabilities;

    // Recreate A -> B -> C while deferring vkDestroySwapchainKHR(A) and vkDestroySwapchainKHR(B).
    create.oldSwapchain       = swapchainA;
    VkSwapchainKHR swapchainB = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(test.runtime->createSwapchain(test.vk.device, &create, nullptr, &swapchainB, &wsi) == VK_SUCCESS);
    const uintptr_t idB = querySwapchainId();

    create.oldSwapchain       = swapchainB;
    VkSwapchainKHR swapchainC = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(test.runtime->createSwapchain(test.vk.device, &create, nullptr, &swapchainC, &wsi) == VK_SUCCESS);
    const uintptr_t idC = querySwapchainId();
    test.swapchain      = swapchainC;

    UNIT_TEST_CHECK(swapchainB != VK_NULL_HANDLE && swapchainC != VK_NULL_HANDLE);
    UNIT_TEST_CHECK(swapchainA != swapchainB && swapchainB != swapchainC && swapchainA != swapchainC);
    UNIT_TEST_CHECK(idA < idB && idB < idC);

    // Retired handles A and B must report VK_ERROR_OUT_OF_DATE_KHR and never invoke driver callbacks.
    static uint32_t driverCalls = 0;
    driverCalls                 = 0;
    auto failAcquire            = [](VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t*) -> VkResult {
        ++driverCalls;
        return VK_SUCCESS;
    };
    auto failAcquire2 = [](VkDevice, const VkAcquireNextImageInfoKHR*, uint32_t*) -> VkResult {
        ++driverCalls;
        return VK_SUCCESS;
    };
    auto failImages = [](VkDevice, VkSwapchainKHR, uint32_t*, VkImage*) -> VkResult {
        ++driverCalls;
        return VK_SUCCESS;
    };
    auto failPresent = [](VkQueue, const VkPresentInfoKHR*) -> VkResult {
        ++driverCalls;
        return VK_SUCCESS;
    };

    for (VkSwapchainKHR retiredHandle : {swapchainA, swapchainB})
    {
        uint32_t index = 0;
        uint32_t count = imageCount;
        UNIT_TEST_CHECK(test.runtime->acquireNextImage(test.vk.device, retiredHandle, UINT64_MAX, VK_NULL_HANDLE, VK_NULL_HANDLE, &index, failAcquire) ==
                        VK_ERROR_OUT_OF_DATE_KHR);
        VkAcquireNextImageInfoKHR acquireInfo{VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR};
        acquireInfo.swapchain  = retiredHandle;
        acquireInfo.timeout    = UINT64_MAX;
        acquireInfo.deviceMask = 1u;
        UNIT_TEST_CHECK(test.runtime->acquireNextImage2(test.vk.device, &acquireInfo, &index, failAcquire2) == VK_ERROR_OUT_OF_DATE_KHR);
        UNIT_TEST_CHECK(test.runtime->getImages(test.vk.device, retiredHandle, &count, nullptr, failImages) == VK_ERROR_OUT_OF_DATE_KHR && count == 0);
        VkImage dummyImages[imageCount]{};
        count = imageCount;
        UNIT_TEST_CHECK(test.runtime->getImages(test.vk.device, retiredHandle, &count, dummyImages, failImages) == VK_ERROR_OUT_OF_DATE_KHR && count == 0);
        VkResult         presentOut = VK_SUCCESS;
        VkPresentInfoKHR presentInfo{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        presentInfo.swapchainCount = 1u;
        presentInfo.pSwapchains    = &retiredHandle;
        presentInfo.pImageIndices  = &index;
        presentInfo.pResults       = &presentOut;
        UNIT_TEST_CHECK(test.runtime->present(test.presentQueue, &presentInfo, failPresent) == VK_ERROR_OUT_OF_DATE_KHR &&
                        presentOut == VK_ERROR_OUT_OF_DATE_KHR);
        UNIT_TEST_CHECK(test.runtime->refreshCycle(test.vk.device, retiredHandle, nullptr, nullptr) == VK_ERROR_OUT_OF_DATE_KHR);
    }
    UNIT_TEST_CHECK(test.runtime->refreshCycle(test.vk.device, swapchainC, nullptr, nullptr) == VK_ERROR_OUT_OF_HOST_MEMORY);
    UNIT_TEST_CHECK(test.runtime->present(test.presentQueue, nullptr, failPresent) == VK_ERROR_OUT_OF_HOST_MEMORY);

    VkSwapchainKHR   multiSwapchains[2]{swapchainC, swapchainA};
    uint32_t         multiIndices[2]{0u, 0u};
    VkResult         multiResults[2]{VK_SUCCESS, VK_SUCCESS};
    VkPresentInfoKHR multiPresent{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    multiPresent.swapchainCount = 2u;
    multiPresent.pSwapchains    = multiSwapchains;
    multiPresent.pImageIndices  = multiIndices;
    multiPresent.pResults       = multiResults;
    UNIT_TEST_CHECK(test.runtime->present(test.presentQueue, &multiPresent, failPresent) == VK_ERROR_SURFACE_LOST_KHR &&
                    multiResults[0] == VK_ERROR_SURFACE_LOST_KHR && multiResults[1] == VK_ERROR_SURFACE_LOST_KHR);

    {
        struct RetiredSyncResources
        {
            VkDevice    device = VK_NULL_HANDLE;
            VkQueue     queue  = VK_NULL_HANDLE;
            VkSemaphore sem    = VK_NULL_HANDLE;
            VkFence     fence  = VK_NULL_HANDLE;
            ~RetiredSyncResources()
            {
                if (queue != VK_NULL_HANDLE)
                    vkQueueWaitIdle(queue);
                if (fence != VK_NULL_HANDLE)
                    vkDestroyFence(device, fence, nullptr);
                if (sem != VK_NULL_HANDLE)
                    vkDestroySemaphore(device, sem, nullptr);
            }
        } syncRes{test.vk.device, test.presentQueue};

        VkSemaphoreCreateInfo semInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        UNIT_TEST_CHECK(vkCreateSemaphore(test.vk.device, &semInfo, nullptr, &syncRes.sem) == VK_SUCCESS);
        VkFenceCreateInfo fenceCreateInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        UNIT_TEST_CHECK(vkCreateFence(test.vk.device, &fenceCreateInfo, nullptr, &syncRes.fence) == VK_SUCCESS);

        VkSubmitInfo signalSemSubmit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        signalSemSubmit.signalSemaphoreCount = 1u;
        signalSemSubmit.pSignalSemaphores    = &syncRes.sem;
        UNIT_TEST_CHECK(vkQueueSubmit(test.presentQueue, 1u, &signalSemSubmit, VK_NULL_HANDLE) == VK_SUCCESS);

        uint32_t                       retiredIdx = 0u;
        VkResult                       retiredOut = VK_SUCCESS;
        VkSwapchainPresentFenceInfoEXT presentFenceInfo{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT};
        presentFenceInfo.swapchainCount = 1u;
        presentFenceInfo.pFences        = &syncRes.fence;
        VkPresentInfoKHR retiredSyncPresent{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        retiredSyncPresent.pNext              = &presentFenceInfo;
        retiredSyncPresent.waitSemaphoreCount = 1u;
        retiredSyncPresent.pWaitSemaphores    = &syncRes.sem;
        retiredSyncPresent.swapchainCount     = 1u;
        retiredSyncPresent.pSwapchains        = &swapchainA;
        retiredSyncPresent.pImageIndices      = &retiredIdx;
        retiredSyncPresent.pResults           = &retiredOut;
        UNIT_TEST_CHECK(test.runtime->present(test.presentQueue, &retiredSyncPresent, failPresent) == VK_ERROR_OUT_OF_DATE_KHR &&
                        retiredOut == VK_ERROR_OUT_OF_DATE_KHR);
        UNIT_TEST_CHECK(vkWaitForFences(test.vk.device, 1u, &syncRes.fence, VK_TRUE, 1'000'000'000ull) == VK_SUCCESS);

        // Re-signaling the same binary semaphore proves the retired present consumed the pending wait.
        UNIT_TEST_CHECK(vkQueueSubmit(test.presentQueue, 1u, &signalSemSubmit, VK_NULL_HANDLE) == VK_SUCCESS);
        VkPipelineStageFlags drainStage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        VkSubmitInfo         drainSemSubmit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        drainSemSubmit.waitSemaphoreCount = 1u;
        drainSemSubmit.pWaitSemaphores    = &syncRes.sem;
        drainSemSubmit.pWaitDstStageMask  = &drainStage;
        UNIT_TEST_CHECK(vkQueueSubmit(test.presentQueue, 1u, &drainSemSubmit, VK_NULL_HANDLE) == VK_SUCCESS);
        UNIT_TEST_CHECK(vkQueueWaitIdle(test.presentQueue) == VK_SUCCESS);
    }
    UNIT_TEST_CHECK(driverCalls == 0);

    // Unrelated secondary native swapchain must pass through with untouched UINT64_MAX timeout.
    create.oldSwapchain              = VK_NULL_HANDLE;
    VkSwapchainKHR secondaryNativeSc = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(test.runtime->createSwapchain(test.vk.device, &create, nullptr, &secondaryNativeSc, &wsi) == VK_SUCCESS);
    UNIT_TEST_CHECK(secondaryNativeSc != VK_NULL_HANDLE && secondaryNativeSc != swapchainC);

    static uint64_t observedNativeTimeout = 0;
    observedNativeTimeout                 = 0;
    uint32_t nativeImageIndex             = 0;
    auto     captureAcquireTimeout        = [](VkDevice, VkSwapchainKHR, uint64_t timeout, VkSemaphore, VkFence, uint32_t* pIndex) -> VkResult {
        observedNativeTimeout = timeout;
        *pIndex               = 0;
        return VK_SUCCESS;
    };
    UNIT_TEST_CHECK(test.runtime->acquireNextImage(
                        test.vk.device, secondaryNativeSc, UINT64_MAX, VK_NULL_HANDLE, VK_NULL_HANDLE, &nativeImageIndex, captureAcquireTimeout) == VK_SUCCESS);
    UNIT_TEST_CHECK(observedNativeTimeout == UINT64_MAX);

    // Deferred destruction of A and B must consume both tombstones without forwarding to driver DestroySwapchainKHR.
    static std::vector<VkSwapchainKHR> driverDestroyed;
    driverDestroyed.clear();
    auto recordDestroy = [](VkDevice, VkSwapchainKHR sc, const VkAllocationCallbacks*) { driverDestroyed.push_back(sc); };

    test.runtime->destroySwapchain(test.vk.device, swapchainA, nullptr, recordDestroy);
    test.runtime->destroySwapchain(test.vk.device, swapchainB, nullptr, recordDestroy);
    UNIT_TEST_CHECK(driverDestroyed.empty());

    test.runtime->destroySwapchain(test.vk.device, secondaryNativeSc, nullptr, recordDestroy);
    UNIT_TEST_CHECK(driverDestroyed.size() == 1 && driverDestroyed[0] == secondaryNativeSc);

    UNIT_TEST_CHECK(test.Render(0.0f, false, false, false, 1u));
    return true;
}

UNIT_TEST_CASE(layer, lock_queue_overflow_unlocks_saved_mutex_across_shutdown)
{
    const auto* runtime = NGFiGetRuntimeApi(NGFiRuntimeVersion, sizeof(NGFiRuntimeApi));
    UNIT_TEST_CHECK(runtime != nullptr);

    // Distinct local stack addresses serve as unique mock Vulkan handles in unit test.
    int                      fakeDevTag = 0;
    VkDevice                 fakeDev    = reinterpret_cast<VkDevice>(&fakeDevTag);
    VkSwapchainCreateInfoKHR createInfo{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    VkSwapchainKHR           dummySc = VK_NULL_HANDLE;
    NGFiSwapchainCreate      wsi{};
    wsi.queues.vkDevice = fakeDev;
    wsi.create          = [](VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR*) { return VK_ERROR_OUT_OF_HOST_MEMORY; };
    UNIT_TEST_CHECK(runtime->createSwapchain(fakeDev, &createInfo, nullptr, &dummySc, &wsi) == VK_ERROR_OUT_OF_HOST_MEMORY);

    constexpr size_t kOverflowQueueCount = kMaxTrackedVkQueues + 1;
    int              qTags[kOverflowQueueCount]{};
    for (size_t i = 0; i < kMaxTrackedVkQueues; ++i)
    {
        // Each array element address represents a distinct VkQueue handle.
        VkQueue q = reinterpret_cast<VkQueue>(&qTags[i]);
        runtime->lockQueue(q);
        runtime->unlockQueue(q);
    }

    // Extra stack element represents the overflow VkQueue handle.
    VkQueue overflowQueue = reinterpret_cast<VkQueue>(&qTags[kMaxTrackedVkQueues]);
    runtime->lockQueue(overflowQueue);
    runtime->shutdownDevice(fakeDev);
    runtime->unlockQueue(overflowQueue);

    std::atomic<bool> acquiredOverflow{false};
    std::thread       probe([&] {
        runtime->lockQueue(VK_NULL_HANDLE);
        acquiredOverflow.store(true, std::memory_order_release);
        runtime->unlockQueue(VK_NULL_HANDLE);
    });
    probe.join();
    UNIT_TEST_CHECK(acquiredOverflow.load(std::memory_order_acquire));
    return true;
}

namespace
{
    struct FiWrapperResetMockProcs
    {
        static void VKAPI_CALL NoopProc()
        {
        }

        static PFN_vkVoidFunction VKAPI_CALL InstanceProc(VkInstance, const char*)
        {
            // Vulkan proc-address callbacks return untyped PFN_vkVoidFunction pointers.
            return reinterpret_cast<PFN_vkVoidFunction>(NoopProc);
        }

        static PFN_vkVoidFunction VKAPI_CALL DeviceProcA(VkDevice, const char*)
        {
            ++lookupsA;
            return reinterpret_cast<PFN_vkVoidFunction>(NoopProc);
        }

        static PFN_vkVoidFunction VKAPI_CALL DeviceProcIncomplete(VkDevice, const char* name)
        {
            ++lookupsIncomplete;
            // Succeed on early lookups and fail on swapchain creation to exercise partial-load cleanup.
            if (name && std::strncmp(name, "vkCreateSwapchainKHR", 20) == 0)
                return nullptr;
            return reinterpret_cast<PFN_vkVoidFunction>(NoopProc);
        }

        static PFN_vkVoidFunction VKAPI_CALL DeviceProcB(VkDevice, const char*)
        {
            ++lookupsB;
            return reinterpret_cast<PFN_vkVoidFunction>(NoopProc);
        }

        static VkResult VKAPI_CALL PassthroughCreateSwapchain(VkDevice,
                                                              const VkSwapchainCreateInfoKHR*,
                                                              const VkAllocationCallbacks*,
                                                              VkSwapchainKHR* pSwapchain)
        {
            ++passthroughCreates;
            *pSwapchain = nativeSwapchain;
            return VK_SUCCESS;
        }

        inline static uint32_t       lookupsA           = 0;
        inline static uint32_t       lookupsIncomplete  = 0;
        inline static uint32_t       lookupsB           = 0;
        inline static uint32_t       passthroughCreates = 0;
        inline static VkSwapchainKHR nativeSwapchain    = VK_NULL_HANDLE;
    };
}  // namespace

UNIT_TEST_CASE(layer, runtime_shutdown_resets_fi_dispatch_table_for_next_device)
{
    const auto* runtime = NGFiGetRuntimeApi(NGFiRuntimeVersion, sizeof(NGFiRuntimeApi));
    UNIT_TEST_CHECK(runtime != nullptr);

    FiWrapperResetMockProcs::lookupsA           = 0;
    FiWrapperResetMockProcs::lookupsIncomplete  = 0;
    FiWrapperResetMockProcs::lookupsB           = 0;
    FiWrapperResetMockProcs::passthroughCreates = 0;

    // Distinct local stack addresses serve as unique mock Vulkan handles in unit test.
    int              instTag                 = 0;
    int              physTag                 = 0;
    int              devATag                 = 0;
    int              devBTag                 = 0;
    int              probeTag                = 0;
    int              scTag                   = 0;
    const VkInstance fakeInst                = reinterpret_cast<VkInstance>(&instTag);
    const auto       fakePhys                = reinterpret_cast<VkPhysicalDevice>(&physTag);
    const VkDevice   devA                    = reinterpret_cast<VkDevice>(&devATag);
    const VkDevice   devB                    = reinterpret_cast<VkDevice>(&devBTag);
    const VkDevice   devProbe                = reinterpret_cast<VkDevice>(&probeTag);
    const auto       mockSc                  = reinterpret_cast<VkSwapchainKHR>(&scTag);
    FiWrapperResetMockProcs::nativeSwapchain = mockSc;

    struct ShutdownGuard
    {
        const NGFiRuntimeApi* api;
        VkDevice              first;
        VkDevice              second;
        ~ShutdownGuard()
        {
            api->shutdownDevice(first);
            api->shutdownDevice(second);
        }
    } guard{runtime, devA, devB};

    VkSwapchainCreateInfoKHR createInfo{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    createInfo.imageExtent = {imageSize, imageSize};

    VkDeviceContext ctxA{devA, fakePhys, FiWrapperResetMockProcs::DeviceProcA, fakeInst, FiWrapperResetMockProcs::InstanceProc};
    VkDeviceContext ctxB{devB, fakePhys, FiWrapperResetMockProcs::DeviceProcB, fakeInst, FiWrapperResetMockProcs::InstanceProc};
    UNIT_TEST_CHECK(runtime->initialize(&ctxA) == 1u);
    UNIT_TEST_CHECK(FiWrapperResetMockProcs::lookupsA > 0u);
    UNIT_TEST_CHECK(runtime->initialize(&ctxB) == 0u);
    UNIT_TEST_CHECK(FiWrapperResetMockProcs::lookupsB == 0u);

    // Unowned devB swapchain creation stays passthrough both while devA is active and after devA shuts down.
    NGFiSwapchainCreate wsiB{};
    wsiB.queues.vkDevice = devB;
    wsiB.create          = FiWrapperResetMockProcs::PassthroughCreateSwapchain;
    VkSwapchainKHR outSc = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(runtime->createSwapchain(devB, &createInfo, nullptr, &outSc, &wsiB) == VK_SUCCESS && outSc == mockSc);
    runtime->shutdownDevice(devA);
    outSc = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(runtime->createSwapchain(devB, &createInfo, nullptr, &outSc, &wsiB) == VK_SUCCESS && outSc == mockSc);
    UNIT_TEST_CHECK(FiWrapperResetMockProcs::passthroughCreates == 2u);
    runtime->shutdownDevice(devB);

    // Partial failure in LoadVulkanFunctions must fail, preserve Unavailable across unrelated shutdown, and restore Inactive on own shutdown.
    VkDeviceContext ctxIncomplete{devB, fakePhys, FiWrapperResetMockProcs::DeviceProcIncomplete, fakeInst, FiWrapperResetMockProcs::InstanceProc};
    UNIT_TEST_CHECK(runtime->initialize(&ctxIncomplete) == 0u);
    UNIT_TEST_CHECK(FiWrapperResetMockProcs::lookupsIncomplete > 0u);
    NGFiLayerStatus status{};
    runtime->getStatus(&status);
    UNIT_TEST_CHECK(status.recreationState == NGFiRecreationStateUnavailable);

    runtime->shutdownDevice(devProbe);
    runtime->getStatus(&status);
    UNIT_TEST_CHECK(status.recreationState == NGFiRecreationStateUnavailable);

    runtime->shutdownDevice(devB);
    runtime->getStatus(&status);
    UNIT_TEST_CHECK(status.recreationState == NGFiRecreationStateInactive);

    // Subsequent valid device creation reloads FiVulkanWrapper from devB's dispatch table.
    UNIT_TEST_CHECK(runtime->initialize(&ctxB) == 1u);
    UNIT_TEST_CHECK(FiWrapperResetMockProcs::lookupsB > 0u);
    runtime->shutdownDevice(devB);
    return true;
}
#elif defined(NGSDK_TEST_LAYER_MODULE)
#include <cstring>
#include <dlfcn.h>
#include <ffx_api/vk/ffx_api_layer.hpp>
#include <vulkan/vk_layer.h>

namespace
{
    void* g_nonFiInstKey = &g_nonFiInstKey;
    void* g_nonFiDevKey  = &g_nonFiDevKey;

    void NonFiDummyProc()
    {
    }

    // Vulkan/dlsym proc-address APIs carry untyped function pointers, and mock dispatchable handles store a dispatch key pointer in word 0.
    PFN_vkVoidFunction NonFiNextDeviceProc(VkDevice, const char* name)
    {
        if (std::strcmp(name, "vkGetDeviceProcAddr") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(NonFiNextDeviceProc);
        if (std::strcmp(name, "vkDestroyDevice") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(+[](VkDevice, const VkAllocationCallbacks*) {});
        return NonFiDummyProc;
    }

    PFN_vkVoidFunction NonFiNextInstanceProc(VkInstance, const char* name)
    {
        if (std::strcmp(name, "vkGetInstanceProcAddr") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(NonFiNextInstanceProc);
        if (std::strcmp(name, "vkCreateInstance") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(+[](const VkInstanceCreateInfo*, const VkAllocationCallbacks*, VkInstance* out) {
                *out = reinterpret_cast<VkInstance>(&g_nonFiInstKey);
                return VK_SUCCESS;
            });
        if (std::strcmp(name, "vkDestroyInstance") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(+[](VkInstance, const VkAllocationCallbacks*) {});
        if (std::strcmp(name, "vkCreateDevice") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(+[](VkPhysicalDevice, const VkDeviceCreateInfo*, const VkAllocationCallbacks*, VkDevice* out) {
                *out = reinterpret_cast<VkDevice>(&g_nonFiDevKey);
                return VK_SUCCESS;
            });
        if (std::strcmp(name, "vkGetPhysicalDeviceProperties") == 0)
            return nullptr;
        return NonFiDummyProc;
    }
}  // namespace

UNIT_TEST_CASE(layer, non_fi_build_disables_pacing_and_wsi_hooks)
{
    static void* const module = dlopen(NGSDK_TEST_LAYER_MODULE, RTLD_NOW | RTLD_LOCAL);
    UNIT_TEST_CHECK(module != nullptr);
    UNIT_TEST_CHECK(dlsym(module, "NGLayerGetSharedStateV1") == nullptr);
    UNIT_TEST_CHECK(dlsym(module, "NGLayer_SetPacingEnabled") == nullptr);
    UNIT_TEST_CHECK(dlsym(module, "NGLayer_SetQueueRoleIndices") == nullptr);

    int                          sentinel = 0;
    ffxContext                   context  = &sentinel;
    ffx::QueryDescLayerContextVK query{};
    query.layerModule = module;
    query.pOutContext = &context;
    UNIT_TEST_CHECK(ffxQuery(nullptr, &query.header) == FFX_API_RETURN_NO_PROVIDER);
    UNIT_TEST_CHECK(context == nullptr);

    const auto getInstanceProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(module, "vkGetInstanceProcAddr"));
    UNIT_TEST_CHECK(getInstanceProc != nullptr);
    const auto createInstance = reinterpret_cast<PFN_vkCreateInstance>(getInstanceProc(VK_NULL_HANDLE, "vkCreateInstance"));
    UNIT_TEST_CHECK(createInstance != nullptr);

    VkLayerInstanceLink       instLink{nullptr, NonFiNextInstanceProc, nullptr};
    VkLayerInstanceCreateInfo instChain{VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO, nullptr, VK_LAYER_LINK_INFO, {&instLink}};
    VkInstanceCreateInfo      instInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, &instChain};
    VkInstance                instance = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(createInstance(&instInfo, nullptr, &instance) == VK_SUCCESS);

    const PFN_vkVoidFunction dummyProc     = NonFiDummyProc;
    const auto               createDevice  = reinterpret_cast<PFN_vkCreateDevice>(getInstanceProc(instance, "vkCreateDevice"));
    const auto               getDeviceProc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(getInstanceProc(instance, "vkGetDeviceProcAddr"));
    UNIT_TEST_CHECK(createDevice != nullptr && reinterpret_cast<PFN_vkVoidFunction>(createDevice) != dummyProc);
    UNIT_TEST_CHECK(getDeviceProc != nullptr && reinterpret_cast<PFN_vkVoidFunction>(getDeviceProc) != dummyProc);
    UNIT_TEST_CHECK(getInstanceProc(instance, "vkCreateSwapchainKHR") == dummyProc);
    UNIT_TEST_CHECK(getInstanceProc(instance, "vkQueuePresentKHR") == dummyProc);
    UNIT_TEST_CHECK(getInstanceProc(instance, "vkQueueSubmit") == dummyProc);
    UNIT_TEST_CHECK(getInstanceProc(instance, "vkQueueBindSparse") == dummyProc);

    VkLayerDeviceLink       devLink{nullptr, NonFiNextInstanceProc, NonFiNextDeviceProc};
    VkLayerDeviceCreateInfo devChain{VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO, nullptr, VK_LAYER_LINK_INFO, {&devLink}};
    const char*             ext = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    VkDeviceCreateInfo      devInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &devChain, 0, 0, nullptr, 0, nullptr, 1, &ext};
    VkDevice                device = VK_NULL_HANDLE;
    UNIT_TEST_CHECK(createDevice(reinterpret_cast<VkPhysicalDevice>(&g_nonFiInstKey), &devInfo, nullptr, &device) == VK_SUCCESS);

    UNIT_TEST_CHECK(getDeviceProc(device, "vkGetDeviceQueue") == dummyProc);
    UNIT_TEST_CHECK(getDeviceProc(device, "vkCreateSwapchainKHR") == dummyProc);
    UNIT_TEST_CHECK(getDeviceProc(device, "vkQueuePresentKHR") == dummyProc);
    UNIT_TEST_CHECK(getDeviceProc(device, "vkQueueSubmit") == dummyProc);
    UNIT_TEST_CHECK(getDeviceProc(device, "vkQueueSubmit2") == dummyProc);
    UNIT_TEST_CHECK(getDeviceProc(device, "vkQueueBindSparse") == dummyProc);
    UNIT_TEST_CHECK(getDeviceProc(device, "vkDeviceWaitIdle") == dummyProc);

    reinterpret_cast<PFN_vkDestroyDevice>(getDeviceProc(device, "vkDestroyDevice"))(device, nullptr);
    reinterpret_cast<PFN_vkDestroyInstance>(getInstanceProc(instance, "vkDestroyInstance"))(instance, nullptr);
    return true;
}
#endif
