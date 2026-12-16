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
 * SPDX-FileCopyrightText: Copyright 2025-2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "FrameInterpolationSwapchainVK.h"

#include "FrameInterpolationSwapchainVK_DebugPacing.h"
#include "FrameInterpolationSwapchainVK_PresentCompletion.h"
#include "FrameInterpolationSwapchainVK_UiComposition.h"
#include "NGLayerLogging.h"

#include <FidelityFX/host/ffx_assert.h>
#include <FidelityFX/host/backends/vk/ffx_vk.h>
#include <FidelityFX/host/backends/vk/vk_wrapper.h>

#include "ffx_logging.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <iterator>
#include <mutex>
#include <new>
#include <type_traits>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

// Queue-idle waits inserted by a capture layer cannot complete if a queued timeline wait needs
// this presenter's next CPU submission. Keep the normal asynchronous schedule outside RenderDoc.
static bool IsRenderDocLoaded()
{
    static const bool loaded = []() {
#if defined(_WIN32)
        const HMODULE renderDoc = GetModuleHandleA("renderdoc.dll");
        const bool    found     = renderDoc != nullptr && GetProcAddress(renderDoc, "RENDERDOC_GetAPI") != nullptr;
#else
        const bool found = dlsym(RTLD_DEFAULT, "RENDERDOC_GetAPI") != nullptr;
#endif
        if (found)
        {
            NGLayerLog(NGLayerLogLevel::Info, "RenderDoc capture compatibility enabled: wait for physical present calls to return");
        }
        return found;
    }();
    return loaded;
}

static void CompleteCapturePresents(FrameinterpolationPresentInfo* presenter, uint64_t value)
{
    if (!IsRenderDocLoaded())
        return;

    {
        const std::lock_guard<std::mutex> lock(presenter->capturePresentMutex);
        presenter->capturePresentCompletedValue = value;
    }
    presenter->capturePresentCondition.notify_all();
}

#if FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
namespace
{
    constexpr uint32_t maximumTargetOutputHz = 1000;
    constexpr uint32_t maximumPacingMode     = 2;

    // Lock order: provider context mutex -> this mutex. Initialization only takes
    // this mutex to copy configuration, never across Vulkan calls.
    std::mutex pacingInitializationMutex;
    uint32_t   initialFramePacingMode = 1;
    uint32_t   initialTargetOutputHz  = 0;
}  // namespace

extern "C" FFX_API FfxErrorCode ffxSetFrameInterpolationSwapchainPacingModeVK(uint32_t framePacingMode)
{
    if (framePacingMode > maximumPacingMode)
        return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "Pacing mode must be 0..2.");

    const std::lock_guard<std::mutex> lock(pacingInitializationMutex);
    initialFramePacingMode = framePacingMode;
    return FFX_OK;
}

extern "C" FFX_API FfxErrorCode ffxSetFrameInterpolationSwapchainTargetHzVK(uint32_t targetOutputHz)
{
    if (targetOutputHz > maximumTargetOutputHz)
        return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "Target output rate must be 0..1000 Hz.");

    const std::lock_guard<std::mutex> lock(pacingInitializationMutex);
    initialTargetOutputHz = targetOutputHz;
    return FFX_OK;
}

static uint64_t getPacingClockFrequency()
{
#ifdef FFX_PLATFORM_WINDOWS
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    return static_cast<uint64_t>(frequency.QuadPart);
#else
    return 1000000000ULL;
#endif
}

static double getPacingDeltaMs(uint64_t pacingDelta)
{
    return static_cast<double>(pacingDelta) * 1000.0 / static_cast<double>(getPacingClockFrequency());
}

static int64_t getPerformanceCountNow()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static uint32_t normalizeDetectedOutputHz(double detectedOutputHz)
{
    constexpr uint32_t refreshRateBuckets[] = {24, 30, 40, 45, 48, 60, 72, 90, 120, 144};
    constexpr double   maximumErrorHz       = 2.0;

    uint32_t normalizedHz = 0;
    double   closestError = maximumErrorHz;
    for (const uint32_t refreshRateHz : refreshRateBuckets)
    {
        const double errorHz = std::abs(detectedOutputHz - static_cast<double>(refreshRateHz));
        if (errorHz < closestError)
        {
            normalizedHz = refreshRateHz;
            closestError = errorHz;
        }
    }
    return normalizedHz;
}

static bool isMaterialRefreshDurationChange(uint64_t previousDurationNs, uint64_t currentDurationNs)
{
    if (previousDurationNs == 0 || currentDurationNs == 0)
        return previousDurationNs != currentDurationNs;

    const double   previousHz     = 1000000000.0 / static_cast<double>(previousDurationNs);
    const double   currentHz      = 1000000000.0 / static_cast<double>(currentDurationNs);
    const uint32_t previousBucket = normalizeDetectedOutputHz(previousHz);
    const uint32_t currentBucket  = normalizeDetectedOutputHz(currentHz);
    if (previousBucket != 0 && previousBucket == currentBucket)
        return false;

    return std::abs(previousHz - currentHz) > 2.0;
}

static void schedulePacingEntry(FrameinterpolationPresentInfo* p, FramePacing::Mailbox<PacingData>& mailbox, const PacingData& entry, const char* stage)
{
    // Defensive fallback timeout: normal eComposeOnPresentQueue handoffs find an empty slot immediately;
    // if an abnormal stall or fallback path leaves pending work unconsumed, wait up to 50 ms before replacing it.
    constexpr uint32_t kPendingWaitMs = 50;
    const PacingData   dropped        = mailbox.put(entry, std::chrono::milliseconds(kPendingWaitMs));
    if (dropped.numFramesToPresent)
    {
        const uint64_t count = ++p->droppedEntries;
        NGLayerLog(NGLayerLogLevel::Warning,
                   "[FISwapchain] Pacing drop: stage=%s reason=pending-timeout frame=%llu replacement=%llu ageMs=%.3f pendingWaitMs=%u total=%llu",
                   stage,
                   static_cast<unsigned long long>(dropped.currentFrameID),
                   static_cast<unsigned long long>(entry.currentFrameID),
                   getPacingDeltaMs(getPerformanceCountNow() - dropped.enqueuedNs),
                   kPendingWaitMs,
                   static_cast<unsigned long long>(count));
    }
}

static void waitForPacingDeadline(FrameinterpolationPresentInfo* p, uint64_t deadline)
{
    waitForPerformanceCount(static_cast<int64_t>(deadline), p->allowHybridSpin.load(), p->hybridSpinTime.load());
}

static void updateFramePacing(FrameinterpolationPresentInfo* p, PacingData& entry, SimpleMovingAverage<10, double>& history)
{
    constexpr uint64_t historyTimeoutNs = 1000000000ULL;
    const uint64_t     delta            = entry.sourcePeriodNs;
    if (entry.resetTimer || delta > historyTimeoutNs)
        history.reset();
    if (delta > 0 && delta <= historyTimeoutNs)
        history.update(static_cast<double>(delta));
    const uint64_t refresh    = p->displayRefreshDurationNs.load();
    const double   average    = history.getAverage() > 0 ? history.getAverage() : static_cast<double>(delta <= historyTimeoutNs ? delta : 0);
    const uint64_t intervalNs = FramePacing::outputInterval(static_cast<uint64_t>(average), entry.numFramesToPresent, p->targetOutputHz, refresh);
    const uint64_t marginNs   = static_cast<uint64_t>(1000000000.0 * p->safetyMarginInSec.load() + history.getVariance() * p->varianceFactor.load());
    for (auto& frame : entry.frames)
    {
        frame.presentQpcDelta      = intervalNs - (std::min)(marginNs, intervalNs / 2);
        frame.frameTimeQpc         = delta;
        frame.frameTimeAverageQpc  = static_cast<uint64_t>(average);
        frame.frameTimeVarianceQpc = static_cast<uint64_t>(history.getVariance());
    }
}
#endif

static bool shouldLogDisplayTimingSample()
{
    static std::atomic<uint32_t> sampleCount{0};
    const uint32_t               sample = sampleCount.fetch_add(1, std::memory_order_relaxed);
    return sample < 8 || sample % 120 == 0;
}

static bool shouldLogP2PacingSample()
{
    static std::atomic<uint32_t> sampleCount{0};
    const uint32_t               sample = sampleCount.fetch_add(1, std::memory_order_relaxed);
    return sample < 8 || sample % 120 == 0;
}

static constexpr const char* ffxLogComponentName()
{
    return "FISwapchain";
}
///////////////////////////////////////////////////////////////////
//                    MODES EXPLAINED
///////////////////////////////////////////////////////////////////
//
// 1. FGSwapchainCompositionMode::eComposeOnPresentQueue
//    - closest mode to DX12
//    - the present queue needs to have graphics and compute capabilities
//    - in FrameInterpolationSwapChainVK::queuePresent:
//      - game queue signals the game semaphore
//      - dispatches the interpolation on the interpolation queue (can be the game queue). This waits for the game semaphore. Signals the interpolation semaphore
//    - interpolation thread:
//      - computes the execution time of the interpolation by waiting on the interpolation semaphore
//      - computes when the second present should be called
//    - present thread (composeAndPresent_presenterThread):
//      - acquires a new backbuffer image.
//      - Present queue waits for the interpolation and image available semaphores then executes the UI composition of the interpolated image. Signals the composition and frame rendered semaphores.
//      - presents the interpolated image (waiting on the frame rendered semaphore).
//      - acquires a new backbuffer image.
//      - Present queue waits for the image available semaphore then executes the UI composition of the real image. Signals the composition, frame rendered and the present semaphores.
//      - thread waits for a given time
//      - presents the real image (waiting on the frame rendered semaphore).
//
//
// 2. FGSwapchainCompositionMode::eComposeOnGameQueue
//    - legacy vulkan mode
//    - the present queue needs to have transfer capability
//    - in FrameInterpolationSwapChainVK::queuePresent:
//      - game queue signals the game semaphore
//      - dispatches the interpolation on the interpolation queue (can be the game queue). This waits for the game semaphore. Signals the interpolation semaphore.
//      - game queue waits for the interpolation semaphore then executes the composition of the interpolated image into an intermediate texture. Copies this texture back into the interpolation buffer. Signals the composition semaphore.
//      - game queue executes the composition of the real image on the game queue into an intermediate texture. Copies this texture back into the replacement buffer. Signals the composition semaphore.
//    - interpolation thread:
//      - computes the execution time of the interpolation by waiting on the interpolation semaphore
//      - computes when the second present should be called
//    - present thread (copyAndPresent_presenterThread):
//      - acquires a new backbuffer image.
//      - present queue waits for composition and image available semaphores then copies the interpolated image (composed with UI) into the backbuffer image. Signals frame rendered and present semaphores.
//      - presents the interpolated image (waiting on the frame rendered semaphore).
//      - acquires a new backbuffer image.
//      - present queue waits for composition and image available semaphores then copies the replacement image (composed with UI) into the backbuffer image. Signals frame rendered and present semaphores.
//      - thread waits for a given time
//      - presents the real image (waiting on the frame rendered semaphore).
//

//////////////////////////////////////////////
/// Helper functions and classes
//////////////////////////////////////////////

#define EXIT_ON_VKRESULT_NOT_SUCCESS(res) \
    if (res != VK_SUCCESS)                \
        return res;

#define FFX_ASSERT_MESSAGE_FORMAT(test, ...)            \
    {                                                   \
        char msg[128];                                  \
        snprintf(msg, 128 * sizeof(char), __VA_ARGS__); \
        FFX_ASSERT_MESSAGE(test, msg);                  \
    }

#define GET_DEVICE_PROC_ADDR(name) name##Proc = (PFN_##name)FiVulkanWrapper().vkGetDeviceProcAddr(device, #name);

#define HAS_FLAG(options, flags) (((options) & (flags)) == (flags))

// Some known states during queue family ownership transfer
struct ImageState
{
    VkAccessFlags accessMask;
    VkImageLayout layout;
};
constexpr ImageState InterpolationBufferTransferState = {VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL};

ImageState getReplacementBufferTransferState(const FrameinterpolationPresentInfo& presentInfo)
{
    return {getVKAccessFlagsFromResourceState2(presentInfo.replacementBufferState), getVKImageLayoutFromResourceState(presentInfo.replacementBufferState)};
}

VkImageMemoryBarrier getImageMemoryBarrier(VkImage       image,
                                           VkAccessFlags srcAccessMask,
                                           VkAccessFlags dstAccessMask,
                                           VkImageLayout oldLayout,
                                           VkImageLayout newLayout,
                                           uint32_t      srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                           uint32_t      dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                           uint32_t      levelCount          = VK_REMAINING_MIP_LEVELS,
                                           uint32_t      layerCount          = VK_REMAINING_ARRAY_LAYERS)
{
    VkImageMemoryBarrier barrier            = {};
    barrier.sType                           = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.pNext                           = nullptr;
    barrier.srcAccessMask                   = srcAccessMask;
    barrier.dstAccessMask                   = dstAccessMask;
    barrier.oldLayout                       = oldLayout;
    barrier.newLayout                       = newLayout;
    barrier.srcQueueFamilyIndex             = srcQueueFamilyIndex;
    barrier.dstQueueFamilyIndex             = dstQueueFamilyIndex;
    barrier.image                           = image;
    barrier.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.baseMipLevel   = 0;
    barrier.subresourceRange.levelCount     = levelCount;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount     = layerCount;

    return barrier;
}

struct ImageBarrierHelper
{
    static const uint32_t Capacity           = 3;
    VkImageMemoryBarrier  barriers[Capacity] = {};
    uint32_t              count              = 0;

    void add(VkImageMemoryBarrier barrier)
    {
        FFX_ASSERT_MESSAGE(count < Capacity, "ImageBarrierHelper capacity exceeded. Please increase it.");
        barriers[count] = barrier;
        ++count;
    }

    template <typename... T>
    void add(T... args)
    {
        add(getImageMemoryBarrier(args...));
    }

    void record(VkCommandBuffer      commandBuffer,
                VkPipelineStageFlags srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VkPipelineStageFlags dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)
    {
        if (count > 0)
        {
            FiVulkanWrapper().vkCmdPipelineBarrier(commandBuffer, srcStageMask, dstStageMask, 0, 0, nullptr, 0, nullptr, count, barriers);
        }
    }
};

inline void flipBarrier(VkImageMemoryBarrier& barrier)
{
    VkAccessFlags dstAccessMask = barrier.dstAccessMask;
    barrier.dstAccessMask       = barrier.srcAccessMask;
    barrier.srcAccessMask       = dstAccessMask;

    VkImageLayout newLayout = barrier.newLayout;
    barrier.newLayout       = barrier.oldLayout;
    barrier.oldLayout       = newLayout;
}

void recordCopy(VkCommandBuffer commandBuffer, VkImage srcImage, VkImage dstImage, uint32_t width, uint32_t height, uint32_t depth = 1)
{
    VkImageCopy imageCopy                   = {};
    imageCopy.srcSubresource.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
    imageCopy.srcSubresource.mipLevel       = 0;
    imageCopy.srcSubresource.baseArrayLayer = 0;
    imageCopy.srcSubresource.layerCount     = 1;
    imageCopy.srcOffset.x                   = 0;
    imageCopy.srcOffset.y                   = 0;
    imageCopy.srcOffset.z                   = 0;
    imageCopy.dstSubresource.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
    imageCopy.dstSubresource.mipLevel       = 0;
    imageCopy.dstSubresource.baseArrayLayer = 0;
    imageCopy.dstSubresource.layerCount     = 1;
    imageCopy.dstOffset.x                   = 0;
    imageCopy.dstOffset.y                   = 0;
    imageCopy.dstOffset.z                   = 0;
    imageCopy.extent.width                  = width;
    imageCopy.extent.height                 = height;
    imageCopy.extent.depth                  = depth;
    FiVulkanWrapper().vkCmdCopyImage(
        commandBuffer, srcImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dstImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &imageCopy);
}

/// Helper class to set the debug name
struct DebugNameSetter
{
    VkDevice                         device;
    PFN_vkSetDebugUtilsObjectNameEXT vkSetDebugUtilsObjectNameEXTProc;

    DebugNameSetter(VkDevice dev)
    {
        device = dev;
        GET_DEVICE_PROC_ADDR(vkSetDebugUtilsObjectNameEXT);
    }

    VkResult setDebugName(void* pObject, VkObjectType type, const char* name)
    {
        if (pObject != nullptr && vkSetDebugUtilsObjectNameEXTProc != nullptr && name != nullptr)
        {
            VkDebugUtilsObjectNameInfoEXT nameInfo = {};
            nameInfo.sType                         = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
            nameInfo.pNext                         = nullptr;
            nameInfo.objectType                    = type;
            nameInfo.objectHandle                  = (uint64_t)pObject;
            nameInfo.pObjectName                   = name;
            return vkSetDebugUtilsObjectNameEXTProc(device, &nameInfo);
        }
        return VK_SUCCESS;
    }

    VkResult setDebugName(void* pObject, VkObjectType type, const char* name, uint32_t i)
    {
        constexpr size_t cBufferSize = 64;
        char             finalName[cBufferSize];
        snprintf(finalName, cBufferSize, name, i);
        return setDebugName(pObject, type, finalName);
    }
};

VkAccessFlags getVKAccessFlagsFromResourceState2(FfxResourceStates state)
{
    switch (state)
    {
    case FFX_RESOURCE_STATE_COMMON:
        return VK_ACCESS_NONE;
    case FFX_RESOURCE_STATE_GENERIC_READ:
        return VK_ACCESS_SHADER_READ_BIT;
    case FFX_RESOURCE_STATE_GENERIC_UAV:
    case FFX_RESOURCE_STATE_COMPUTE_UAV:
    case FFX_RESOURCE_STATE_PIXEL_UAV:
        return VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    case FFX_RESOURCE_STATE_COMPUTE_READ:
    case FFX_RESOURCE_STATE_PIXEL_READ:
    case FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ:
        return VK_ACCESS_SHADER_READ_BIT;
    case FFX_RESOURCE_STATE_COPY_SRC:
        return VK_ACCESS_TRANSFER_READ_BIT;
    case FFX_RESOURCE_STATE_COPY_DEST:
        return VK_ACCESS_TRANSFER_WRITE_BIT;
    case FFX_RESOURCE_STATE_INDIRECT_ARGUMENT:
        return VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    case FFX_RESOURCE_STATE_PRESENT:
        return VK_ACCESS_NONE;
    case FFX_RESOURCE_STATE_RENDER_TARGET:
        return VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
    case FFX_RESOURCE_STATE_DEPTH_ATTACHEMENT:
        return VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    case FFX_RESOURCE_STATE_DEPTH_STENCIL_READ:
        return VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
    default:
        FFX_ASSERT_MESSAGE(false, "State flag not yet supported");
        return VK_ACCESS_SHADER_READ_BIT;
    }
}

VkImageLayout getVKImageLayoutFromResourceState2(FfxResourceStates state)
{
    switch (state)
    {
    case FFX_RESOURCE_STATE_COMMON:
        return VK_IMAGE_LAYOUT_GENERAL;
    case FFX_RESOURCE_STATE_GENERIC_READ:
        return VK_IMAGE_LAYOUT_GENERAL;
    case FFX_RESOURCE_STATE_GENERIC_UAV:
    case FFX_RESOURCE_STATE_COMPUTE_UAV:
    case FFX_RESOURCE_STATE_PIXEL_UAV:
        return VK_IMAGE_LAYOUT_GENERAL;
    case FFX_RESOURCE_STATE_COMPUTE_READ:
    case FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ:
    case FFX_RESOURCE_STATE_PIXEL_READ:
        return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    case FFX_RESOURCE_STATE_COPY_SRC:
        return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    case FFX_RESOURCE_STATE_COPY_DEST:
        return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    case FFX_RESOURCE_STATE_PRESENT:
        return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    case FFX_RESOURCE_STATE_RENDER_TARGET:
        return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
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

VkPipelineStageFlags getVKPipelineStageFlagsFromResourceState2(FfxResourceStates state)
{
    switch (state)
    {
    case (FFX_RESOURCE_STATE_COMMON):
    case (FFX_RESOURCE_STATE_GENERIC_READ):
    case (FFX_RESOURCE_STATE_GENERIC_UAV):
    case (FFX_RESOURCE_STATE_COMPUTE_UAV):
    case (FFX_RESOURCE_STATE_COMPUTE_READ):
        return VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    case (FFX_RESOURCE_STATE_PIXEL_UAV):
    case (FFX_RESOURCE_STATE_PIXEL_READ):
        return VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    case (FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ):
        return VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    case (FFX_RESOURCE_STATE_INDIRECT_ARGUMENT):
        return VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
    case FFX_RESOURCE_STATE_COPY_SRC:
    case FFX_RESOURCE_STATE_COPY_DEST:
        return VK_PIPELINE_STAGE_TRANSFER_BIT;
    case FFX_RESOURCE_STATE_PRESENT:
        return VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    case FFX_RESOURCE_STATE_RENDER_TARGET:
        return VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    case FFX_RESOURCE_STATE_DEPTH_ATTACHEMENT:
        return VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    case FFX_RESOURCE_STATE_DEPTH_STENCIL_READ:
        return VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    default:
        FFX_ASSERT_MESSAGE(false, "Pipeline stage flag not yet supported");
        return VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    }
}

// Put the wait semaphores from the VkPresentInfo into the SubmissionSemaphores
void addPresentInfoSemaphores(const VkPresentInfoKHR* pPresentInfo,
                              SubmissionSemaphores&   toWait,
                              VkSemaphore             chainedTimelineSemaphore = VK_NULL_HANDLE,
                              uint64_t                chainedTimelineValue     = 0)
{
    if (chainedTimelineSemaphore != VK_NULL_HANDLE && chainedTimelineValue != 0)
    {
        toWait.add(chainedTimelineSemaphore, chainedTimelineValue);
    }

    if (pPresentInfo == nullptr || pPresentInfo->pWaitSemaphores == nullptr)
        return;

    for (uint32_t i = 0; i < pPresentInfo->waitSemaphoreCount; ++i)
    {
        toWait.add(pPresentInfo->pWaitSemaphores[i]);  // those aren't timeline semaphores
    }
}

struct PresentPNextScanResult
{
    VkFence presentFence        = VK_NULL_HANDLE;
    bool    hasUnsupportedNodes = false;
};

PresentPNextScanResult scanPresentPNextChain(const void* pNext)
{
    PresentPNextScanResult result{};
    auto                   inspectNode = [&](const VkBaseInStructure* node) {
        if (node->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT)
        {
            // Vulkan pNext structure dispatch after matching sType.
            const auto* fenceInfo = reinterpret_cast<const VkSwapchainPresentFenceInfoEXT*>(node);
            if (fenceInfo->swapchainCount > 0 && fenceInfo->pFences != nullptr)
            {
                if (fenceInfo->pFences[0] != VK_NULL_HANDLE)
                {
                    if (result.presentFence == VK_NULL_HANDLE)
                        result.presentFence = fenceInfo->pFences[0];
                    else
                        result.hasUnsupportedNodes = true;
                }
            }
            else
            {
                result.hasUnsupportedNodes = true;
            }
        }
        else
        {
            result.hasUnsupportedNodes = true;
        }
    };

    const auto* slow = static_cast<const VkBaseInStructure*>(pNext);
    const auto* fast = slow;
    while (slow != nullptr)
    {
        inspectNode(slow);
        slow = slow->pNext;
        if (fast != nullptr && fast->pNext != nullptr)
        {
            fast = fast->pNext->pNext;
            if (slow != nullptr && slow == fast)
            {
                result.hasUnsupportedNodes = true;
                const auto* cycleStart     = slow;
                do
                {
                    inspectNode(slow);
                    slow = slow->pNext;
                } while (slow != nullptr && slow != cycleStart);
                break;
            }
        }
        else
        {
            fast = nullptr;
        }
    }
    return result;
}

uint32_t findMemoryType(const VkPhysicalDeviceMemoryProperties& memProperties, uint32_t memoryTypeBits, VkMemoryPropertyFlags properties)
{
    for (uint32_t i = 0; i < memProperties.memoryTypeCount; i++)
    {
        if ((memoryTypeBits & (1 << i)) && (memProperties.memoryTypes[i].propertyFlags & properties) == properties)
        {
            return i;
        }
    }
    return 0u;
};

bool waitForSemaphoreValue(
    VkDevice device, VkSemaphore semaphore, uint64_t value, uint64_t nanoseconds = UINT64_MAX, FfxWaitCallbackFunc waitCallback = nullptr)
{
    if (value == 0)
        return true;

    if (device != VK_NULL_HANDLE && semaphore != VK_NULL_HANDLE && FiVulkanWrapper().vkWaitSemaphores != nullptr)
    {
        VkSemaphoreWaitInfo waitInfo = {};
        waitInfo.sType               = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
        waitInfo.pNext               = nullptr;
        waitInfo.flags               = 0;
        waitInfo.semaphoreCount      = 1;
        waitInfo.pSemaphores         = &semaphore;
        waitInfo.pValues             = &value;
        VkResult res                 = VK_TIMEOUT;
        if (nanoseconds == UINT64_MAX)
        {
            if (waitCallback)
            {
                uint64_t waitIntervalInNanoSeconds = 1000000;  //1ms
                res                                = FiVulkanWrapper().vkWaitSemaphores(device, &waitInfo, waitIntervalInNanoSeconds);
                while (res == VK_TIMEOUT)
                {
                    res = FiVulkanWrapper().vkWaitSemaphores(device, &waitInfo, waitIntervalInNanoSeconds);
                    waitCallback("FenceName", value);
                }
            }
            else
            {
                res = FiVulkanWrapper().vkWaitSemaphores(device, &waitInfo, nanoseconds);
            }
        }
        else
        {
            res = FiVulkanWrapper().vkWaitSemaphores(device, &waitInfo, nanoseconds);
        }

        return (res == VK_SUCCESS);
    }

    return false;
}

#ifdef FFX_PLATFORM_WINDOWS
inline void SafeCloseHandle(HANDLE& handle)
{
    if (handle)
    {
        CloseHandle(handle);
        handle = NULL;
    }
}
#endif

FrameInterpolationSwapChainVK* createFrameInterpolationSwapChain(const VkAllocationCallbacks* pAllocator)
{
    FrameInterpolationSwapChainVK* pSwapChainVK = nullptr;
    if (pAllocator != nullptr && pAllocator->pfnAllocation != nullptr)
    {
        void* pData  = pAllocator->pfnAllocation(pAllocator->pUserData,
                                                sizeof(FrameInterpolationSwapChainVK),
                                                std::alignment_of<FrameInterpolationSwapChainVK>::value,
                                                VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
        pSwapChainVK = new (pData) FrameInterpolationSwapChainVK();
    }
    else
    {
        pSwapChainVK = new FrameInterpolationSwapChainVK();
        if (pAllocator != nullptr && pAllocator->pfnInternalAllocation != nullptr)
        {
            pAllocator->pfnInternalAllocation(
                pAllocator->pUserData, sizeof(FrameInterpolationSwapChainVK), VK_INTERNAL_ALLOCATION_TYPE_EXECUTABLE, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
        }
    }
    return pSwapChainVK;
}

void deleteFrameInterpolationSwapChain(FrameInterpolationSwapChainVK* pSwapChainVK)
{
    if (pSwapChainVK != nullptr)
    {
        const VkAllocationCallbacks* objectAllocator = pSwapChainVK->getAllocationCallbacks();
        if (objectAllocator != nullptr && objectAllocator->pfnFree != nullptr)
        {
            pSwapChainVK->~FrameInterpolationSwapChainVK();
            objectAllocator->pfnFree(objectAllocator->pUserData, pSwapChainVK);
        }
        else
        {
            delete pSwapChainVK;
            if (objectAllocator != nullptr && objectAllocator->pfnInternalFree != nullptr)
            {
                objectAllocator->pfnInternalFree(objectAllocator->pUserData,
                                                 sizeof(FrameInterpolationSwapChainVK),
                                                 VK_INTERNAL_ALLOCATION_TYPE_EXECUTABLE,
                                                 VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
            }
        }
    }
}

VkResult FrameInterpolationSwapChainVK::createImage(ReplacementResource&                    resource,
                                                    VkImageCreateInfo&                      info,
                                                    FfxSurfaceFormat                        format,
                                                    const char*                             name,
                                                    const VkPhysicalDeviceMemoryProperties& memProperties,
                                                    const VkAllocationCallbacks*            pAllocator)
{
    VkResult res = FiVulkanWrapper().vkCreateImage(presentInfo.device, &info, pAllocator, &resource.image);
    EXIT_ON_VKRESULT_NOT_SUCCESS(res);

    if (res == VK_SUCCESS)
    {
        DebugNameSetter debugNameSetter(presentInfo.device);
        debugNameSetter.setDebugName(resource.image, VK_OBJECT_TYPE_IMAGE, name);  // it's fine if this fails

        resource.description.type     = FFX_RESOURCE_TYPE_TEXTURE2D;
        resource.description.format   = format;
        resource.description.width    = info.extent.width;
        resource.description.height   = info.extent.height;
        resource.description.depth    = info.extent.depth;
        resource.description.mipCount = info.mipLevels;
        resource.description.flags    = FFX_RESOURCE_FLAGS_NONE;
        resource.description.usage    = static_cast<FfxResourceUsage>(FFX_RESOURCE_USAGE_RENDERTARGET | FFX_RESOURCE_USAGE_UAV);

        VkMemoryRequirements memRequirements;
        FiVulkanWrapper().vkGetImageMemoryRequirements(presentInfo.device, resource.image, &memRequirements);

        VkMemoryAllocateInfo allocateInfo = {};
        allocateInfo.sType                = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocateInfo.pNext                = nullptr;
        allocateInfo.allocationSize       = memRequirements.size;
        allocateInfo.memoryTypeIndex      = findMemoryType(memProperties, memRequirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        res                               = FiVulkanWrapper().vkAllocateMemory(presentInfo.device, &allocateInfo, pAllocator, &resource.memory);

        if (res == VK_SUCCESS)
        {
            resource.allocationSize = allocateInfo.allocationSize;
            totalUsageInBytes += resource.allocationSize;
        }
    }

    if (res == VK_SUCCESS)
        res = FiVulkanWrapper().vkBindImageMemory(presentInfo.device, resource.image, resource.memory, 0);

    if (res != VK_SUCCESS)
        destroyImage(resource, pAllocator);

    return res;
}

VkResult FrameInterpolationSwapChainVK::createImage(ReplacementResource&                    resource,
                                                    VkImageCreateInfo&                      info,
                                                    FfxSurfaceFormat                        format,
                                                    const char*                             name,
                                                    uint32_t                                index,
                                                    const VkPhysicalDeviceMemoryProperties& memProperties,
                                                    const VkAllocationCallbacks*            pAllocator)
{
    constexpr size_t cBufferSize = 64;
    char             finalName[cBufferSize];
    snprintf(finalName, cBufferSize, name, index);
    return createImage(resource, info, format, finalName, memProperties, pAllocator);
}

void FrameInterpolationSwapChainVK::destroyImage(ReplacementResource& resource, const VkAllocationCallbacks* pAllocator)
{
    if (resource.image != VK_NULL_HANDLE)
    {
        FiVulkanWrapper().vkDestroyImage(presentInfo.device, resource.image, pAllocator);
        resource.image = VK_NULL_HANDLE;
    }
    if (resource.memory != VK_NULL_HANDLE)
    {
        FiVulkanWrapper().vkFreeMemory(presentInfo.device, resource.memory, pAllocator);
        resource.memory = VK_NULL_HANDLE;
        totalUsageInBytes -= resource.allocationSize;
        resource.allocationSize = 0;
    }
}

//////////////////////////////////////////////
/// Vulkan API overridden functions
//////////////////////////////////////////////

VkResult vkAcquireNextImageFFX(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* pImageIndex)
{
    if (swapchain != VK_NULL_HANDLE)
    {
        FrameInterpolationSwapChainVK* pSwapChainVK = reinterpret_cast<FrameInterpolationSwapChainVK*>(swapchain);
        return pSwapChainVK->acquireNextImage(device, swapchain, timeout, semaphore, fence, pImageIndex);
    }
    else
    {
        // vkAcquireNextImageKHR would crash if swapchain is null.
        return VK_ERROR_SURFACE_LOST_KHR;
    }
}

VkResult vkCreateSwapchainFFX(VkDevice                           device,
                              const VkSwapchainCreateInfoKHR*    pCreateInfo,
                              const VkAllocationCallbacks*       pAllocator,
                              VkSwapchainKHR*                    pSwapchain,
                              const VkFrameInterpolationInfoFFX* pFrameInterpolationInfo)
{
    if (pCreateInfo == nullptr || pFrameInterpolationInfo == nullptr)
        return VK_ERROR_INITIALIZATION_FAILED;

    FrameInterpolationSwapChainVK* pSwapChainVK = createFrameInterpolationSwapChain(pAllocator);
    pSwapChainVK->setAllocationCallbacks(pAllocator);
    VkResult result = pSwapChainVK->init(pCreateInfo, pFrameInterpolationInfo);
    if (result == VK_SUCCESS)
    {
        *pSwapchain = reinterpret_cast<VkSwapchainKHR>(pSwapChainVK);
    }
    else
    {
        pSwapChainVK->destroySwapchain(device, pAllocator);
        deleteFrameInterpolationSwapChain(pSwapChainVK);
        pSwapChainVK = nullptr;
    }
    return result;
}

void vkDestroySwapchainFFX(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator)
{
    if (swapchain != VK_NULL_HANDLE)
    {
        FrameInterpolationSwapChainVK* pSwapChainVK = reinterpret_cast<FrameInterpolationSwapChainVK*>(swapchain);
        pSwapChainVK->destroySwapchain(device, pAllocator);
        deleteFrameInterpolationSwapChain(pSwapChainVK);
    }
}

VkResult vkGetSwapchainImagesFFX(VkDevice device, VkSwapchainKHR swapchain, uint32_t* pSwapchainImageCount, VkImage* pSwapchainImages)
{
    if (swapchain != VK_NULL_HANDLE)
    {
        FrameInterpolationSwapChainVK* pSwapChainVK = reinterpret_cast<FrameInterpolationSwapChainVK*>(swapchain);
        return pSwapChainVK->getSwapchainImages(device, pSwapchainImageCount, pSwapchainImages);
    }
    else
    {
        // vkGetSwapchainImagesKHR would crash if swapchain is null.
        // no need to handle the case where pSwapchainImageCount is null as Vulkan itself doesn't handle it
        pSwapchainImageCount = 0;
        return VK_INCOMPLETE;
    }
}

VkResult vkQueuePresentFFX(VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
{
    if (pPresentInfo->swapchainCount == 0)
    {
        return VK_SUCCESS;
    }
    // We DO NOT support multiple swapchains for now as there is no way to know which swapchain is a frame interpolation one.
    // We need to assume that the only one that is passed is indeed a frame interpolation one.
    FFX_ASSERT_MESSAGE(pPresentInfo->swapchainCount == 1, "vkQueuePresentFFX doesn't support multiple swapchains");
    FrameInterpolationSwapChainVK* pSwapChainVK = reinterpret_cast<FrameInterpolationSwapChainVK*>(pPresentInfo->pSwapchains[0]);
    if (pSwapChainVK != nullptr)
    {
        VkResult res = pSwapChainVK->queuePresent(queue, pPresentInfo);
        if (pPresentInfo->pResults != nullptr)
        {
            pPresentInfo->pResults[0] = res;
        }
        return res;
    }

    return VK_ERROR_SURFACE_LOST_KHR;
}

// Provided by VK_EXT_hdr_metadata
void vkSetHdrMetadataFFX(VkDevice device, uint32_t swapchainCount, const VkSwapchainKHR* pSwapchains, const VkHdrMetadataEXT* pMetadata)
{
    for (uint32_t i = 0; i < swapchainCount; ++i)
    {
        FrameInterpolationSwapChainVK* pSwapChainVK = reinterpret_cast<FrameInterpolationSwapChainVK*>(pSwapchains[i]);
        pSwapChainVK->setHdrMetadata(device, &pMetadata[i]);
    }
}

//////////////////////////////////////////////
/// FFX additional functions
//////////////////////////////////////////////

uint64_t getLastPresentCountFFX(VkSwapchainKHR swapchain)
{
    FrameInterpolationSwapChainVK* pSwapChainVK = reinterpret_cast<FrameInterpolationSwapChainVK*>(swapchain);
    return pSwapChainVK->getLastPresentCount();
}

//////////////////////////////////////////////
/// FFX API overridden functions
//////////////////////////////////////////////

FFX_API FfxErrorCode ffxGetSwapchainReplacementFunctionsVK(FfxDevice ffxDevice, FfxSwapchainReplacementFunctions* functions)
{
    functions->createSwapchainFFX    = vkCreateSwapchainFFX;
    functions->destroySwapchainKHR   = vkDestroySwapchainFFX;
    functions->getSwapchainImagesKHR = vkGetSwapchainImagesFFX;
    functions->acquireNextImageKHR   = vkAcquireNextImageFFX;
    functions->queuePresentKHR       = vkQueuePresentFFX;

    // for extensions, make sure the base functions exist
    VkDevice device = static_cast<VkDevice>(ffxDevice);
    FFX_ASSERT(device != VK_NULL_HANDLE);

    // VK_EXT_hdr_metadata
    if (FiVulkanWrapper().vkGetDeviceProcAddr(device, "vkSetHdrMetadataEXT") != nullptr)
        functions->setHdrMetadataEXT = vkSetHdrMetadataFFX;
    else
        functions->setHdrMetadataEXT = nullptr;

    // additional functions only available for frame interpolation swapchain
    functions->getLastPresentCountFFX = getLastPresentCountFFX;

    return FFX_OK;
}

FfxErrorCode ffxRegisterFrameinterpolationUiResourceVK(FfxSwapchain gameSwapChain, const FfxResource& uiResource, uint32_t flags)
{
    FrameInterpolationSwapChainVK* pSwapChainVK = reinterpret_cast<FrameInterpolationSwapChainVK*>(gameSwapChain);
    pSwapChainVK->registerUiResource(uiResource, flags);
    return FFX_OK;
}

FFX_API FfxErrorCode ffxSetFrameGenerationConfigToSwapchainVK(FfxFrameGenerationConfig const* config)
{
    FfxErrorCode result = FFX_ERROR_INVALID_ARGUMENT;

    FFX_RETURN_ON_ERROR(config != nullptr, FFX_ERROR_INVALID_POINTER);
    FFX_RETURN_ON_ERROR(config->swapChain != nullptr, FFX_ERROR_INVALID_ARGUMENT);
    if (config->swapChain)
    {
        FrameInterpolationSwapChainVK* frameinterpolationSwapchain = reinterpret_cast<FrameInterpolationSwapChainVK*>(config->swapChain);
        if (frameinterpolationSwapchain != VK_NULL_HANDLE)
        {
            frameinterpolationSwapchain->setFrameGenerationConfig(config);
            result = FFX_OK;
        }
    }

    return FFX_OK;
}

FfxErrorCode ffxConfigureFrameInterpolationSwapchainVK(FfxSwapchain gameSwapChain, FfxFrameInterpolationSwapchainConfigureKey key, void* valuePtr)
{
    if (nullptr == gameSwapChain)
    {
        return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "the game swapchain is nullptr!");
    }

    FrameInterpolationSwapChainVK* pSwapChainVK = reinterpret_cast<FrameInterpolationSwapChainVK*>(gameSwapChain);
    switch (key)
    {
    case FFX_FI_SWAPCHAIN_CONFIGURE_KEY_WAITCALLBACK:
        pSwapChainVK->setWaitCallback(reinterpret_cast<FfxWaitCallbackFunc>(valuePtr));
        return FFX_OK;
    case FFX_FI_SWAPCHAIN_CONFIGURE_KEY_FRAMEPACINGTUNING:
#ifdef FFX_PLATFORM_WINDOWS
        if (valuePtr != nullptr)
        {
            pSwapChainVK->setFramePacingTuning(static_cast<FfxSwapchainFramePacingTuning*>(valuePtr));
        }
        return FFX_OK;
#else
        return pSwapChainVK->setFramePacingTuning(static_cast<FfxSwapchainFramePacingTuning*>(valuePtr)) ? FFX_OK : FFX_ERROR_INVALID_ARGUMENT;
#endif
    default:
        break;
    }

    return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "the swapchain configuration key is not recognized");
}

FfxResource ffxGetFrameinterpolationTextureVK(FfxSwapchain gameSwapChain)
{
    FrameInterpolationSwapChainVK* pSwapChainVK = reinterpret_cast<FrameInterpolationSwapChainVK*>(gameSwapChain);
    FfxResource                    res          = pSwapChainVK->interpolationOutput(0);
    return res;
}

FfxErrorCode ffxGetFrameinterpolationCommandlistVK(FfxSwapchain gameSwapChain, FfxCommandList& gameCommandlist)
{
    FrameInterpolationSwapChainVK* frameinterpolationSwapchain = reinterpret_cast<FrameInterpolationSwapChainVK*>(gameSwapChain);

    gameCommandlist = reinterpret_cast<FfxCommandList>(frameinterpolationSwapchain->getInterpolationCommandList());

    return FFX_OK;
}

FfxErrorCode ffxReplaceSwapchainForFrameinterpolationVK(FfxCommandQueue                    gameQueue,
                                                        FfxSwapchain&                      gameSwapChain,
                                                        const VkSwapchainCreateInfoKHR*    swapchainCreateInfo,
                                                        const VkFrameInterpolationInfoFFX* frameInterpolationInfo)
{
    FfxErrorCode status = FFX_OK;

    VkSwapchainKHR gameSwapchain = reinterpret_cast<VkSwapchainKHR>(gameSwapChain);
    FFX_ASSERT(swapchainCreateInfo != VK_NULL_HANDLE);

    if (frameInterpolationInfo == nullptr)
        return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "frame interpolation configuration is null");

    FFX_ASSERT(frameInterpolationInfo->device != VK_NULL_HANDLE);
    FFX_ASSERT(frameInterpolationInfo->physicalDevice != VK_NULL_HANDLE);
    FFX_ASSERT(gameQueue != VK_NULL_HANDLE);
    FFX_ASSERT(gameQueue == frameInterpolationInfo->gameQueue.queue);

    const VkAllocationCallbacks* pAllocator = frameInterpolationInfo->pAllocator;
    VkSwapchainCreateInfoKHR     createInfo = *swapchainCreateInfo;  // copy

    // createInfo.oldSwapchain should be the same as gameSwapchain if not VK_NULL_HANDLE
    if (createInfo.oldSwapchain != VK_NULL_HANDLE && createInfo.oldSwapchain != gameSwapchain)
        return ffxLogError(FFX_ERROR_INVALID_ARGUMENT, "the old swapchain does not match the swapchain being replaced");

    // Use the old swapchain to help resource reuse during recreation.
    createInfo.oldSwapchain = gameSwapchain;

    FrameInterpolationSwapChainVK* pSwapChainVK = createFrameInterpolationSwapChain(pAllocator);
    pSwapChainVK->setAllocationCallbacks(pAllocator);
    pSwapChainVK->setRetiredSwapchain(gameSwapchain);
    VkResult result = pSwapChainVK->init(&createInfo, frameInterpolationInfo);
    if (result != VK_SUCCESS)
    {
        pSwapChainVK->destroySwapchain(frameInterpolationInfo->device, pAllocator);
        deleteFrameInterpolationSwapChain(pSwapChainVK);
        pSwapChainVK = nullptr;
        status       = FFX_ERROR_BACKEND_API_ERROR;
    }

    gameSwapChain = reinterpret_cast<VkSwapchainKHR>(pSwapChainVK);

    FFX_RETURN_ON_ERROR(status == FFX_OK, status);
    return FFX_OK;
}

FfxErrorCode ffxWaitForPresents(FfxSwapchain gameSwapChain)
{
    if (gameSwapChain == nullptr)
        return FFX_ERROR_INVALID_ARGUMENT;

    FrameInterpolationSwapChainVK* frameinterpolationSwapchain = reinterpret_cast<FrameInterpolationSwapChainVK*>(gameSwapChain);
    return frameinterpolationSwapchain->waitForPresents() ? FFX_OK : FFX_ERROR_BACKEND_API_ERROR;
}

FfxErrorCode ffxFrameInterpolationSwapchainGetGpuMemoryUsageVK(FfxSwapchain gameSwapChain, FfxEffectMemoryUsage* vramUsage)
{
    FFX_RETURN_ON_ERROR(vramUsage, FFX_ERROR_INVALID_POINTER);
    FrameInterpolationSwapChainVK* pSwapChainVK = reinterpret_cast<FrameInterpolationSwapChainVK*>(gameSwapChain);

    pSwapChainVK->getGpuMemoryUsage(vramUsage);

    return FFX_OK;
}

//////////////////////////////////////////////
/// Present
//////////////////////////////////////////////
VkResult presentToSwapChain(FrameinterpolationPresentInfo* pPresenter,
                            uint32_t                       imageIndex,
                            uint64_t                       desiredPresentTime = 0,
                            PacingData::FrameType          frameType          = PacingData::Real,
                            uint64_t                       frameID            = 0,
                            uint32_t                       outputCount        = 1,
                            VkFence                        presentFence       = VK_NULL_HANDLE)
{
    VkSwapchainPresentFenceInfoEXT presentFenceInfo = {};
    presentFenceInfo.sType                          = VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT;
    presentFenceInfo.pNext                          = nullptr;
    presentFenceInfo.swapchainCount                 = 1;
    presentFenceInfo.pFences                        = &presentFence;

    VkPresentInfoKHR presentInfoKHR   = {};
    presentInfoKHR.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    presentInfoKHR.pNext              = presentFence != VK_NULL_HANDLE ? &presentFenceInfo : nullptr;
    presentInfoKHR.waitSemaphoreCount = 1;
    // Reuse is ordered by acquiring this image again, not by CPU present return.
    presentInfoKHR.pWaitSemaphores = &pPresenter->frameRenderedSemaphores[imageIndex];
    presentInfoKHR.swapchainCount  = 1;
    presentInfoKHR.pSwapchains     = &pPresenter->realSwapchain;
    presentInfoKHR.pImageIndices   = &imageIndex;
    presentInfoKHR.pResults        = nullptr;  // Optional
    VkResult res                   = VK_SUCCESS;
    uint32_t timingPresentId       = 0;

    // Serialize with submits/presents using the same queue-mutex registry, including
    // aliased SDK queue roles. External queue access must participate in this protocol
    // or be synchronized separately by the caller.
    std::lock_guard<std::mutex> queueSubmissionLock(GetVkQueueSubmissionMutex(pPresenter->presentQueue.queue, pPresenter->device));

#ifdef FFX_PLATFORM_WINDOWS
    EnterCriticalSection(&pPresenter->swapchainCriticalSection);
    res = FiVulkanWrapper().vkQueuePresentKHR(pPresenter->presentQueue.queue, &presentInfoKHR);
    LeaveCriticalSection(&pPresenter->swapchainCriticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    VkPresentTimeGOOGLE presentTime = {};
    VkPresentTimesInfoGOOGLE presentTimesInfo = {};
    if (pPresenter->displayRefreshDurationNs != 0 && (desiredPresentTime != 0 || pPresenter->pfnGetPastPresentationTiming != nullptr))
    {
        std::lock_guard<std::mutex> timingLock(pPresenter->displayTimingMutex);
        timingPresentId = pPresenter->displayPresentId++;
        pPresenter->displayExpectations.record(timingPresentId, pPresenter->displayExpectedIntervalNs.load(std::memory_order_relaxed));
        presentTime.presentID = timingPresentId;
        presentTime.desiredPresentTime = desiredPresentTime;
        presentTimesInfo.sType = VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE;
        presentTimesInfo.pNext = presentInfoKHR.pNext;
        presentTimesInfo.swapchainCount = 1;
        presentTimesInfo.pTimes = &presentTime;
        presentInfoKHR.pNext = &presentTimesInfo;
    }
    pthread_mutex_lock(&pPresenter->swapchainMutex);
    res = FiVulkanWrapper().vkQueuePresentKHR(pPresenter->presentQueue.queue, &presentInfoKHR);
    pthread_mutex_unlock(&pPresenter->swapchainMutex);
#endif
    ++(pPresenter->realPresentCount);
    if (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)
    {
        if (pPresenter->recordPhysicalPresent)
            pPresenter->recordPhysicalPresent();
        if (pPresenter->loggedOutputCount != outputCount)
        {
            pPresenter->loggedOutputCount   = outputCount;
            pPresenter->physicalPresentLogs = 0;
        }
        constexpr uint32_t physicalPresentLogLimit = 4;
        if (pPresenter->physicalPresentLogs < physicalPresentLogLimit)
        {
            ++pPresenter->physicalPresentLogs;
            NGLayerLog(NGLayerLogLevel::Info,
                       "[SDKFI] physical presenter=%p frame=%llu output=%s ordinal=%u/%u result=%d",
                       pPresenter,
                       static_cast<unsigned long long>(frameID),
                       frameType == PacingData::Interpolated_1 ? "interpolated" : "real",
                       outputCount == 1 ? 1u : static_cast<uint32_t>(frameType) + 1,
                       outputCount,
                       res);
        }
        if (!pPresenter->firstPresentLogged[frameType])
        {
            pPresenter->firstPresentLogged[frameType] = true;
            NGLayerLog(NGLayerLogLevel::Info,
                       "[FISwapchain] %s submitted successfully",
                       frameType == PacingData::Interpolated_1 ? "P1 interpolated frame" : "P2 real frame");
        }
    }
    return res;
}

static bool acquireCompositeCommandLists(FrameinterpolationPresentInfo* pPresenter,
                                         const PacingData*              pPacingEntry,
                                         const VulkanQueue              compositionQueue,
                                         VkCommands*&                   outDebugList,
                                         VkCommands*&                   outPresentList)
{
    outDebugList   = nullptr;
    outPresentList = nullptr;
    if (pPacingEntry->drawDebugPacingLines)
    {
        outDebugList = pPresenter->commandPool.get(pPresenter->device, compositionQueue, "debugPacingCommandList");
        if (outDebugList == nullptr)
            return false;
    }
    if (pPacingEntry->presentCallback)
    {
        outPresentList = pPresenter->commandPool.get(pPresenter->device, compositionQueue, "compositeCommandList");
        if (outPresentList == nullptr)
        {
            if (outDebugList)
                outDebugList->unoccupy();
            return false;
        }
    }
    return true;
}

VkResult compositeSwapChainFrame(FrameinterpolationPresentInfo* pPresenter,
                                 const PacingData*              pPacingEntry,
                                 const PacingData::FrameType    frameType,
                                 const uint32_t                 realSwapchainImageIndex,
                                 const VulkanQueue              compositionQueue,
                                 VkCommands*                    debugCommandList,
                                 VkCommands*                    presentCommandList,
                                 SubmissionSemaphores&          semaphoresToWait,
                                 SubmissionSemaphores&          semaphoresToSignal,
                                 bool&                          uiSurfaceTransfered)
{
    const ImageState             ReplacementBufferTransferState = getReplacementBufferTransferState(*pPresenter);
    const PacingData::FrameInfo& frameInfo                      = pPacingEntry->frames[frameType];
    const bool                   skipAdditionalUi               = frameType == PacingData::FrameType::Real && pPacingEntry->realFrameHasUi;
    const FfxResource            currentUi                      = skipAdditionalUi ? FfxResource{} : pPacingEntry->uiSurface;

    semaphoresToWait.add(pPresenter->interpolationSemaphore, frameInfo.interpolationCompletedSemaphoreValue);
    semaphoresToSignal.add(pPresenter->compositionSemaphore, frameInfo.presentIndex);

    if (pPacingEntry->drawDebugPacingLines)
    {
        VkCommandBuffer compositeCommandBuffer = debugCommandList->reset();

        FfxPresentCallbackDescription desc{};
        desc.commandList         = ffxGetCommandListVK(compositeCommandBuffer);
        desc.device              = pPresenter->device;
        desc.isInterpolatedFrame = frameType != PacingData::FrameType::Real;
        desc.outputSwapChainBuffer =
            ffxGetResourceVK(pPresenter->compositionOutput.image, pPresenter->compositionOutput.description, nullptr, FFX_RESOURCE_STATE_COPY_SRC);
        desc.currentBackBuffer = frameInfo.resource;
        desc.currentUI         = currentUi;
        desc.usePremulAlpha    = pPacingEntry->usePremulAlphaComposite;
        desc.frameID           = pPacingEntry->currentFrameID;

        FfxDebugPacingContext debugPacingContext;
        debugPacingContext.physicalDevice = pPresenter->physicalDevice;

        ffxFrameInterpolationDebugPacing(&desc, &debugPacingContext);

        SubmissionSemaphores toSignalDummy;
        const VkResult       debugRes = debugCommandList->execute(semaphoresToWait, toSignalDummy);
        if (debugRes != VK_SUCCESS)
        {
            if (presentCommandList)
                presentCommandList->unoccupy();
            return debugRes;
        }
    }

    if (pPacingEntry->presentCallback)
    {
        VkCommandBuffer compositeCommandBuffer = presentCommandList->reset();

        FfxPresentCallbackDescription desc{};
        desc.commandList         = ffxGetCommandListVK(compositeCommandBuffer);
        desc.device              = pPresenter->device;
        desc.isInterpolatedFrame = frameType != PacingData::FrameType::Real;
        if (pPresenter->compositionMode == FGSwapchainCompositionMode::eComposeOnPresentQueue)
        {
            desc.outputSwapChainBuffer = ffxGetResourceVK(
                pPresenter->realSwapchainImages[realSwapchainImageIndex], pPresenter->realSwapchainImageDescription, nullptr, FFX_RESOURCE_STATE_PRESENT);
        }
        if (pPresenter->compositionMode == FGSwapchainCompositionMode::eComposeOnGameQueue)
        {
            desc.outputSwapChainBuffer =
                ffxGetResourceVK(pPresenter->compositionOutput.image, pPresenter->compositionOutput.description, nullptr, FFX_RESOURCE_STATE_COPY_SRC);
        }
        desc.currentBackBuffer = frameInfo.resource;
        desc.currentUI         = currentUi;
        desc.usePremulAlpha    = pPacingEntry->usePremulAlphaComposite;
        desc.frameID           = pPacingEntry->currentFrameID;

        // queue family ownership transfer for interpolation output & UI surface
        ImageBarrierHelper preCallbackBarriers;
        if (pPresenter->interpolationQueue.familyIndex != compositionQueue.familyIndex)
        {
            if (frameType == PacingData::FrameType::Interpolated_1)
            {
                // this is the interpolation buffer
                preCallbackBarriers.add(static_cast<VkImage>(frameInfo.resource.resource),
                                        InterpolationBufferTransferState.accessMask,
                                        InterpolationBufferTransferState.accessMask,
                                        InterpolationBufferTransferState.layout,
                                        InterpolationBufferTransferState.layout,
                                        pPresenter->interpolationQueue.familyIndex,
                                        compositionQueue.familyIndex);
            }
            else if (frameType == PacingData::FrameType::Real)
            {
                // this is the replacement buffer
                preCallbackBarriers.add(static_cast<VkImage>(frameInfo.resource.resource),
                                        ReplacementBufferTransferState.accessMask,
                                        ReplacementBufferTransferState.accessMask,
                                        ReplacementBufferTransferState.layout,
                                        ReplacementBufferTransferState.layout,
                                        pPresenter->interpolationQueue.familyIndex,
                                        compositionQueue.familyIndex);
            }
        }
        if (!uiSurfaceTransfered)
        {
            preCallbackBarriers.add(pPresenter->queueFamilyOwnershipTransferGameToPresent(pPacingEntry->uiSurface));
            uiSurfaceTransfered = true;
        }

        if (pPresenter->compositionMode == FGSwapchainCompositionMode::eComposeOnPresentQueue)
        {
            // change real image to present layout
            preCallbackBarriers.add(pPresenter->realSwapchainImages[realSwapchainImageIndex], 0, 0, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        }
        else if (pPresenter->compositionMode == FGSwapchainCompositionMode::eComposeOnGameQueue)
        {
            // prepare for copy
            preCallbackBarriers.add(
                pPresenter->compositionOutput.image, 0, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        }

        preCallbackBarriers.record(compositeCommandBuffer);

        pPacingEntry->presentCallback(&desc, pPacingEntry->presentCallbackContext);

        if (pPresenter->compositionMode == FGSwapchainCompositionMode::eComposeOnGameQueue)
        {
            // copy back the content of the composition in the replacement or the interpolation output buffer
            ImageBarrierHelper preCopyBarriers;

            // composition output buffer is already in a VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL layout on the compose queue
            // just set resource to copy dest layout
            preCopyBarriers.add(static_cast<VkImage>(frameInfo.resource.resource),
                                0,
                                VK_ACCESS_TRANSFER_WRITE_BIT,
                                VK_IMAGE_LAYOUT_UNDEFINED,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            preCopyBarriers.record(compositeCommandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

            recordCopy(compositeCommandBuffer,
                       pPresenter->compositionOutput.image,
                       static_cast<VkImage>(frameInfo.resource.resource),
                       pPresenter->realSwapchainImageDescription.width,
                       pPresenter->realSwapchainImageDescription.height);

            ImageBarrierHelper postCopyBarriers;

            const bool releaseToPresent = compositionQueue.familyIndex != pPresenter->presentQueue.familyIndex;
            postCopyBarriers.add(static_cast<VkImage>(frameInfo.resource.resource),
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                                 releaseToPresent ? 0 : VK_ACCESS_TRANSFER_READ_BIT,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                 // this will handle the queue family ownership transfer if any
                                 compositionQueue.familyIndex,
                                 pPresenter->presentQueue.familyIndex);

            postCopyBarriers.record(compositeCommandBuffer,
                                    VK_PIPELINE_STAGE_TRANSFER_BIT,
                                    releaseToPresent ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT);
        }

        return presentCommandList->execute(semaphoresToWait, semaphoresToSignal);
    }
    else
    {
        return pPresenter->presentQueue.submit(VK_NULL_HANDLE, semaphoresToWait, semaphoresToSignal);
    }
}

static VkResult releasePresentFrameWithoutDisplay(FrameinterpolationPresentInfo* presenter,
                                                  VkCommands*                    returnList,
                                                  const PacingData::FrameInfo&   frameInfo,
                                                  uint32_t                       frameType,
                                                  SubmissionSemaphores&          toWait,
                                                  SubmissionSemaphores&          timelineToSignal)
{
    const uint32_t releaseTargetFamily =
        (frameType == PacingData::FrameType::Interpolated_1) ? presenter->interpolationQueue.familyIndex : presenter->gameQueue.familyIndex;
    const bool needAcquireFromGame   = (presenter->gameQueue.familyIndex != presenter->presentQueue.familyIndex);
    const bool needReleaseToProducer = (releaseTargetFamily != presenter->presentQueue.familyIndex);

    VkCommandBuffer cmd = returnList->reset();
    if (needAcquireFromGame)
    {
        ImageBarrierHelper acquireBarriers;
        acquireBarriers.add(static_cast<VkImage>(frameInfo.resource.resource),
                            0,
                            0,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            presenter->gameQueue.familyIndex,
                            presenter->presentQueue.familyIndex);
        acquireBarriers.record(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    }
    if (needReleaseToProducer)
    {
        ImageBarrierHelper releaseBarriers;
        releaseBarriers.add(static_cast<VkImage>(frameInfo.resource.resource),
                            0,
                            0,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            presenter->presentQueue.familyIndex,
                            releaseTargetFamily);
        releaseBarriers.record(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }

    return returnList->execute(toWait, timelineToSignal);
}

static VkResult finishCopySubmit(FrameinterpolationPresentInfo* presenter, uint64_t index, VkResult result)
{
    {
        std::lock_guard<std::mutex> lock(presenter->copyMutex);
        if (result == VK_SUCCESS)
            presenter->copySubmitted.store(index);
        else
            presenter->copySubmitError.store(result);
    }
    presenter->copyCondition.notify_all();
    return result;
}

// Do not queue a GPU wait for a return submission that failed or has not yet been made.
static VkResult waitForCopySubmit(FrameinterpolationPresentInfo& presenter, uint64_t index, uint64_t timeout = UINT64_MAX)
{
    index      = (std::min)(index, presenter.copyScheduled.load());
    auto ready = [&] { return presenter.copySubmitted.load() >= index || presenter.copySubmitError.load() != VK_SUCCESS; };
    if (!ready())
    {
        std::unique_lock<std::mutex> lock(presenter.copyMutex);
        if (timeout == UINT64_MAX)
            presenter.copyCondition.wait(lock, ready);
        else if (!presenter.copyCondition.wait_for(lock, std::chrono::nanoseconds(timeout), ready))
            return VK_TIMEOUT;
    }
    return presenter.copySubmitError.load();
}

static VkResult prepareCopyPresent(FrameinterpolationPresentInfo* presenter, const PacingData& entry, uint32_t frameType, uint32_t& imageIndex)
{
    const auto& frame    = entry.frames[frameType];
    auto&       commands = presenter->copyPresentLists[frameType];
    VkResult    result   = commands.waitForReuse();
    if (result != VK_SUCCESS)
    {
        return finishCopySubmit(presenter, frame.presentIndex, result);
    }
    commands.occupy(presenter->presentQueue, "presentCommandList");

    SubmissionSemaphores waits, signals;
    waits.add(presenter->compositionSemaphore, frame.presentIndex);
    signals.add(presenter->presentSemaphore, frame.presentIndex);
    if (frame.presentIndex == entry.replacementBufferSemaphoreSignal)
        signals.add(presenter->replacementBufferSemaphore, frame.presentIndex);

    VkSemaphore    available = VK_NULL_HANDLE;
    const VkResult acquired  = presenter->acquireNextRealImage(imageIndex, available);
    if (acquired != VK_SUCCESS && acquired != VK_SUBOPTIMAL_KHR)
    {
        result = releasePresentFrameWithoutDisplay(presenter, &commands, frame, frameType, waits, signals);
    }
    else
    {
        waits.add(available);
        signals.add(presenter->frameRenderedSemaphores[imageIndex]);
        VkCommandBuffer cmd           = commands.reset();
        VkImage         src           = static_cast<VkImage>(frame.resource.resource);
        VkImage         dst           = presenter->realSwapchainImages[imageIndex];
        const auto      presentFamily = presenter->presentQueue.familyIndex;

        ImageBarrierHelper before;
        before.add(dst, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        if (presenter->gameQueue.familyIndex != presentFamily)
            before.add(src,
                       0,
                       VK_ACCESS_TRANSFER_READ_BIT,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       presenter->gameQueue.familyIndex,
                       presentFamily);
        before.record(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        recordCopy(cmd, src, dst, presenter->realSwapchainImageDescription.width, presenter->realSwapchainImageDescription.height);
        ImageBarrierHelper after;
        after.add(dst, VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        const auto producerFamily = frameType == PacingData::FrameType::Real ? presenter->gameQueue.familyIndex : presenter->interpolationQueue.familyIndex;
        if (producerFamily != presentFamily)
            after.add(
                src, VK_ACCESS_TRANSFER_READ_BIT, 0, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, presentFamily, producerFamily);
        after.record(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        result = commands.execute(waits, signals);
    }
    if (finishCopySubmit(presenter, frame.presentIndex, result) != VK_SUCCESS)
        return result;
    presenter->lastPresentSemaphoreValue = frame.presentIndex;
    return acquired;
}

#ifdef FFX_PLATFORM_WINDOWS
DWORD WINAPI copyAndPresent_presenterThread(LPVOID pParam)
{
    FrameinterpolationPresentInfo* presenter = static_cast<FrameinterpolationPresentInfo*>(pParam);

    if (presenter)
    {
        int64_t previousPresentQpc = 0;

        while (!presenter->shutdown)
        {
            WaitForSingleObject(presenter->pacerEvent, INFINITE);

            if (!presenter->shutdown)
            {
                EnterCriticalSection(&presenter->scheduledFrameCriticalSection);

                PacingData entry = presenter->scheduledPresents;
                presenter->scheduledPresents.invalidate();

                LeaveCriticalSection(&presenter->scheduledFrameCriticalSection);

                if (entry.numFramesToPresent > 0 && presenter->copySubmitError.load() == VK_SUCCESS)
                {
                    // we might have dropped entries so have to update here, otherwise we might deadlock
                    // we need to track the latest signaled value to avoid validation warnings
                    if (presenter->lastPresentSemaphoreValue != entry.numFramesSentForPresentationBase)
                    {
                        const VkResult submitRes =
                            presenter->presentQueue.submit(VK_NULL_HANDLE, presenter->presentSemaphore, entry.numFramesSentForPresentationBase);
                        FFX_ASSERT_MESSAGE_FORMAT(
                            submitRes == VK_SUCCESS, "[copyAndPresent_presenterThread] presentQueue semaphore sync submit failed with error %d", submitRes);
                        if (submitRes != VK_SUCCESS)
                            presenter->lastPresentResult.store(submitRes);
                        presenter->lastPresentSemaphoreValue = entry.numFramesSentForPresentationBase;
                    }

                    for (uint32_t frameType = 0; frameType < PacingData::FrameType::Count; frameType++)
                    {
                        const PacingData::FrameInfo& frameInfo = entry.frames[frameType];
                        if (frameInfo.doPresent)
                        {
                            uint32_t imageIndex = 0;
                            VkResult res        = prepareCopyPresent(presenter, entry, frameType, imageIndex);
                            if (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)
                            {
                                waitForPerformanceCount(previousPresentQpc + frameInfo.presentQpcDelta);
                                QueryPerformanceCounter(reinterpret_cast<LARGE_INTEGER*>(&previousPresentQpc));
                                res = presentToSwapChain(
                                    presenter, imageIndex, 0, static_cast<PacingData::FrameType>(frameType), entry.currentFrameID, entry.numFramesToPresent);
                            }
                            presenter->lastPresentResult.store(res);
                            if (presenter->copySubmitError.load() != VK_SUCCESS)
                                break;
                        }
                    }

                    const uint64_t numFramesSentForPresentation = entry.numFramesSentForPresentationBase + entry.numFramesToPresent;
                    CompleteCapturePresents(presenter, numFramesSentForPresentation);
                }
            }
        }
    }

    return 0;
}
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX

static uint64_t phaseFollowingInterval(const FrameinterpolationPresentInfo* p, uint64_t refresh)
{
    if (p->framePacingMode != 1 || !p->pfnGetRefreshCycleDuration || !p->pfnGetPastPresentationTiming)
        return 0;
    return FramePacing::phaseFollowingInterval(p->targetOutputHz, refresh);
}

// Poll vkGetPastPresentationTimingGOOGLE to keep the vsync anchor fresh.
// Called once per PacingData entry, before the per-frame present loop.
static void refreshVsyncAnchor(FrameinterpolationPresentInfo* p, const PacingData& entry)
{
    std::lock_guard<std::mutex> timingLock(p->displayTimingMutex);
    if (entry.resetTimer)
    {
        p->displayIdealPresentNs = 0;
        p->displayCpuPhaseAnchorNs = 0;
    }
    if (p->pfnGetRefreshCycleDuration)
    {
        VkRefreshCycleDurationGOOGLE cycle{};
        const VkResult result = p->pfnGetRefreshCycleDuration(p->device, p->realSwapchain, &cycle);
        if (result == VK_SUCCESS && cycle.refreshDuration > 0)
        {
            p->displayRefreshQueryFailed = false;
            const uint64_t previousRefreshDurationNs = p->displayRefreshDurationNs.load();
            if (isMaterialRefreshDurationChange(previousRefreshDurationNs, cycle.refreshDuration))
            {
                NGLayerLog(NGLayerLogLevel::Info,
                           "[FISwapchain] Refresh changed: oldNs=%llu refreshNs=%llu",
                           static_cast<unsigned long long>(previousRefreshDurationNs),
                           static_cast<unsigned long long>(cycle.refreshDuration));
                p->displayRefreshDurationNs = cycle.refreshDuration;
                p->displayVsyncAnchorNs = 0;
                p->displayLastActualPresentNs = 0;
                p->displayCumulativePhaseErrorNs = 0;
                p->displayLastExpectedValid = false;
                p->displayIdealPresentNs = 0;
                p->displayCpuPhaseAnchorNs = 0;
                // Delayed records from the previous refresh regime cannot anchor the new one.
                p->displayTimingEpochNs = getPerformanceCountNow();
            }
        }
        else if (!p->displayRefreshQueryFailed)
        {
            p->displayRefreshQueryFailed = true;
            NGLayerLog(NGLayerLogLevel::Warning,
                       "[FISwapchain] Refresh query failed: result=%d refreshNs=%llu; retaining last known refresh",
                       result,
                       static_cast<unsigned long long>(cycle.refreshDuration));
        }
    }
    const uint64_t refresh = p->displayRefreshDurationNs.load();
    const uint64_t phaseInterval = phaseFollowingInterval(p, refresh);
    p->displayExpectedIntervalNs.store(
        phaseInterval ? phaseInterval
                      : FramePacing::outputInterval(entry.frames[PacingData::Real].frameTimeAverageQpc, entry.numFramesToPresent, p->targetOutputHz, refresh),
        std::memory_order_relaxed);
    if (!p->pfnGetPastPresentationTiming)
        return;
    uint32_t availableCount = 0;
    const VkResult countResult = p->pfnGetPastPresentationTiming(p->device, p->realSwapchain, &availableCount, nullptr);
    if (countResult != VK_SUCCESS || availableCount == 0)
    {
        if (countResult != VK_SUCCESS)
        {
            static std::atomic<bool> LoggedPastTimingFailure{false};
            if (!LoggedPastTimingFailure.exchange(true, std::memory_order_relaxed))
            {
                NGLayerLog(NGLayerLogLevel::Warning,
                           "[FISwapchain] VK_GOOGLE_display_timing count query failed (result=%d); "
                           "CPU P2 pacing will remain uncorrected",
                           static_cast<int>(countResult));
            }
        }
        return;
    }
    constexpr uint32_t kMaxPastPresentationTimings = 64u;
    uint32_t count = (std::min)(availableCount, kMaxPastPresentationTimings);
    VkPastPresentationTimingGOOGLE timings[kMaxPastPresentationTimings]{};
    const VkResult timingResult = p->pfnGetPastPresentationTiming(p->device, p->realSwapchain, &count, timings);
    if ((timingResult == VK_SUCCESS || timingResult == VK_INCOMPLETE) && count > 0)
    {
        count = (std::min)(count, kMaxPastPresentationTimings);
        bool consumed[kMaxPastPresentationTimings]{};
        // Timestamp order bootstraps even near rollover; serial arithmetic rejects
        // stale IDs after the first sample. VK_INCOMPLETE still contains valid records.
        while (true)
        {
            const uint32_t nextIndex =
                FramePacing::nextTimingIndex(timings, count, consumed, p->displayLastActualPresentId, p->displayLastActualPresentNs, p->displayTimingEpochNs);

            if (nextIndex == count)
                break;

            consumed[nextIndex] = true;
            const VkPastPresentationTimingGOOGLE& timing = timings[nextIndex];
            const uint64_t previousActual = p->displayLastActualPresentNs;
            const uint32_t previousId = p->displayLastActualPresentId;
            uint64_t expectedPosition = 0;
            const bool expectedValid = p->displayExpectations.lookup(timing.presentID, expectedPosition);
            const bool phaseValid = previousActual != 0 && expectedValid && p->displayLastExpectedValid;
            const int64_t intervalNs = previousActual == 0 ? 0 : static_cast<int64_t>(timing.actualPresentTime - previousActual);
            const int64_t expectedIntervalNs = phaseValid ? static_cast<int64_t>(expectedPosition - p->displayLastExpectedPositionNs) : 0;
            const int64_t phaseErrorNs = phaseValid ? intervalNs - expectedIntervalNs : 0;
            p->displayCumulativePhaseErrorNs = phaseValid ? p->displayCumulativePhaseErrorNs + phaseErrorNs : 0;
            p->displayLastExpectedPositionNs = expectedPosition;
            p->displayLastExpectedValid = expectedValid;

            p->displayLastActualPresentNs = timing.actualPresentTime;
            p->displayLastActualPresentId = timing.presentID;
            if (p->framePacingMode == 1)
                p->displayVsyncAnchorNs = timing.actualPresentTime;
            if (shouldLogDisplayTimingSample())
            {
                NGLayerLog(NGLayerLogLevel::Trace,
                           "[FISwapchain] VK_GOOGLE_display_timing anchor: timingId=%u actualPresentNs=%llu previousTimingId=%u "
                           "intervalNs=%lld expectedIntervalNs=%lld phaseErrorNs=%lld cumulativePhaseErrorNs=%lld presentMarginNs=%llu pacingMode=%u "
                           "samples=%u phaseValid=%u",
                           timing.presentID,
                           static_cast<unsigned long long>(timing.actualPresentTime),
                           previousId,
                           static_cast<long long>(intervalNs),
                           static_cast<long long>(expectedIntervalNs),
                           static_cast<long long>(phaseErrorNs),
                           static_cast<long long>(p->displayCumulativePhaseErrorNs),
                           static_cast<unsigned long long>(timing.presentMargin),
                           p->framePacingMode,
                           count,
                           phaseValid ? 1u : 0u);
            }
        }
    }
    else if (timingResult != VK_SUCCESS && timingResult != VK_INCOMPLETE)
    {
        static std::atomic<bool> LoggedPastTimingFailure{false};
        if (!LoggedPastTimingFailure.exchange(true, std::memory_order_relaxed))
        {
            NGLayerLog(NGLayerLogLevel::Warning,
                       "[FISwapchain] VK_GOOGLE_display_timing past query failed (result=%d count=%u); "
                       "CPU P2 pacing will remain uncorrected",
                       static_cast<int>(timingResult),
                       count);
        }
    }
}

static uint64_t waitForNextPresent(FrameinterpolationPresentInfo* p,
                                   const PacingData& entry,
                                   // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): Present timestamp precedes the frame-type index.
                                   uint64_t previousPresentNs,
                                   uint32_t frameType,
                                   bool asyncPresentPipeline = false,
                                   uint64_t* p1PlannedTargetNs = nullptr,
                                   uint64_t genGpuDoneNs = 0)
{
    const uint64_t interval = p->displayExpectedIntervalNs.load(std::memory_order_relaxed);
    if (!interval || ((!asyncPresentPipeline || p->framePacingMode == 2) && !previousPresentNs))
        return 0;

    const uint64_t now = getPerformanceCountNow();
    const uint64_t refresh = p->displayRefreshDurationNs.load();
    constexpr uint64_t kMinHalfRefreshLeadPeriodNs = 6000000ULL;
    const auto& frame = entry.frames[PacingData::Real];
    uint64_t anchor = p->framePacingMode == 1 ? p->displayVsyncAnchorNs : 0;
    const bool isFifoPresent = (entry.presentMode == VK_PRESENT_MODE_FIFO_KHR || entry.presentMode == VK_PRESENT_MODE_FIFO_RELAXED_KHR);
    const bool useDesiredPresentTime = FramePacing::shouldUseDesiredPresentTime(p->framePacingMode, isFifoPresent, anchor, refresh, interval);
    // Base lead time (1 ms) reserved before target deadline for OS sleep wakeup and vkQueuePresentKHR WSI submission
    // (image acquire and composition have already been submitted prior to sleeping in asyncPresentPipeline).
    constexpr uint64_t kBasePresentLeadNs = 1000000ULL;
    const uint64_t baseLead = kBasePresentLeadNs + static_cast<uint64_t>(p->safetyMarginInSec.load() * 1000000000.0 +
                                                                         static_cast<double>(frame.frameTimeVarianceQpc) * p->varianceFactor.load());
    const uint64_t lead = useDesiredPresentTime ? (std::max)(baseLead, refresh)
                                                : ((anchor && refresh >= kMinHalfRefreshLeadPeriodNs) ? (std::max)(baseLead, refresh / 2) : baseLead);
    int64_t phaseCorrection = 0;
    const bool phaseFollow = !entry.resetTimer && interval == phaseFollowingInterval(p, refresh);
    if (phaseFollow)
        anchor = FramePacing::followPresentationPhase(p->displayCpuPhaseAnchorNs, p->displayIdealPresentNs, anchor, refresh, interval, now, phaseCorrection);
    else
        p->displayCpuPhaseAnchorNs = 0;

    if (p->framePacingMode != 2 && frameType == PacingData::Real && p1PlannedTargetNs)
        FramePacing::reconcileGeneratedPresentSlot(p->displayIdealPresentNs, *p1PlannedTargetNs, genGpuDoneNs, anchor, refresh);

    // Carry the ideal (unquantized) phase forward. Feeding rounded display slots
    // back into this clock would turn 90 Hz on a 120 Hz panel into 60 Hz.
    uint64_t plannedTargetNs = 0;
    const uint64_t deadline = p->framePacingMode == 2
                                  ? FramePacing::advanceRelativePresentationDeadline(p->displayIdealPresentNs, previousPresentNs, interval, lead)
                                  : FramePacing::advancePresentationDeadline(p->displayIdealPresentNs, now, interval, anchor, refresh, lead, &plannedTargetNs);
    if (frameType == PacingData::Interpolated_1 && p1PlannedTargetNs)
        *p1PlannedTargetNs = plannedTargetNs;
    if (deadline > now)
        waitForPacingDeadline(p, deadline);
    if (shouldLogP2PacingSample())
    {
        NGLayerLog(NGLayerLogLevel::Trace,
                   "[FISwapchain] CPU pacing: refreshNs=%llu anchorNs=%llu intervalNs=%llu leadNs=%llu "
                   "sleepNs=%llu wakeErrorNs=%lld phaseFollow=%u phaseCorrectionNs=%lld",
                   static_cast<unsigned long long>(refresh),
                   static_cast<unsigned long long>(anchor),
                   static_cast<unsigned long long>(interval),
                   static_cast<unsigned long long>(lead),
                   static_cast<unsigned long long>(deadline > now ? deadline - now : 0),
                   static_cast<long long>(getPerformanceCountNow() - static_cast<int64_t>(deadline)),
                   phaseFollow ? 1u : 0u,
                   static_cast<long long>(phaseCorrection));
    }
    return FramePacing::desiredPresentTimeForSlot(useDesiredPresentTime, plannedTargetNs, refresh);
}

void* copyAndPresent_presenterThread(void* arg)
{
    FrameinterpolationPresentInfo* presenter = static_cast<FrameinterpolationPresentInfo*>(arg);

    if (presenter)
    {
        uint64_t previousPresentNs = 0;

        while (!presenter->shutdown)
        {
            pthread_mutex_lock(&presenter->pacerMutex);
            while (!presenter->pacerEventSignaled)
                pthread_cond_wait(&presenter->pacerCond, &presenter->pacerMutex);
            presenter->pacerEventSignaled = false;
            pthread_mutex_unlock(&presenter->pacerMutex);

            if (!presenter->shutdown)
            {
                PacingData entry = presenter->scheduledPresents.take();

                if (entry.numFramesToPresent > 0 && presenter->copySubmitError.load() == VK_SUCCESS)
                {
                    // we might have dropped entries so have to update here, otherwise we might deadlock
                    // we need to track the latest signaled value to avoid validation warnings
                    if (presenter->lastPresentSemaphoreValue != entry.numFramesSentForPresentationBase)
                    {
                        const VkResult submitRes =
                            presenter->presentQueue.submit(VK_NULL_HANDLE, presenter->presentSemaphore, entry.numFramesSentForPresentationBase);
                        FFX_ASSERT_MESSAGE_FORMAT(
                            submitRes == VK_SUCCESS, "[copyAndPresent_presenterThread] presentQueue semaphore sync submit failed with error %d", submitRes);
                        if (submitRes != VK_SUCCESS)
                            presenter->lastPresentResult.store(submitRes);
                        presenter->lastPresentSemaphoreValue = entry.numFramesSentForPresentationBase;
                    }

                    // Source/target cadence is clamped to the current display capability.
                    refreshVsyncAnchor(presenter, entry);

                    for (uint32_t frameType = 0; frameType < PacingData::FrameType::Count; frameType++)
                    {
                        const PacingData::FrameInfo& frameInfo = entry.frames[frameType];
                        if (frameInfo.doPresent)
                        {
                            const uint64_t desiredPresentTime = waitForNextPresent(presenter, entry, previousPresentNs, frameType);
                            uint32_t imageIndex = 0;
                            VkResult res = prepareCopyPresent(presenter, entry, frameType, imageIndex);
                            if (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)
                            {
                                const uint64_t submitted = getPerformanceCountNow();
                                res = presentToSwapChain(presenter,
                                                         imageIndex,
                                                         desiredPresentTime,
                                                         static_cast<PacingData::FrameType>(frameType),
                                                         entry.currentFrameID,
                                                         entry.numFramesToPresent);
                                if (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)
                                    previousPresentNs = submitted;
                            }
                            presenter->lastPresentResult.store(res);
                            if (presenter->copySubmitError.load() != VK_SUCCESS)
                                break;
                            if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR)
                                presenter->displayCpuPhaseAnchorNs = 0;
                        }
                    }

                    const uint64_t numFramesSentForPresentation = entry.numFramesSentForPresentationBase + entry.numFramesToPresent;
                    CompleteCapturePresents(presenter, numFramesSentForPresentation);
                }
            }
        }
    }

    return 0;
}
#endif

#ifdef FFX_PLATFORM_WINDOWS
DWORD WINAPI composeAndPresent_presenterThread(LPVOID pParam)
{
    FrameinterpolationPresentInfo* presenter = static_cast<FrameinterpolationPresentInfo*>(pParam);

    if (presenter)
    {
        int64_t previousPresentQpc = 0;

        while (!presenter->shutdown)
        {
            WaitForSingleObject(presenter->pacerEvent, INFINITE);

            if (!presenter->shutdown)
            {
                EnterCriticalSection(&presenter->scheduledFrameCriticalSection);

                PacingData entry = presenter->scheduledPresents;
                presenter->scheduledPresents.invalidate();

                LeaveCriticalSection(&presenter->scheduledFrameCriticalSection);

                if (entry.numFramesToPresent > 0)
                {
                    // we might have dropped entries so have to update here, otherwise we might deadlock
                    // we need to track the latest signaled value to avoid validation warnings
                    if (presenter->lastPresentSemaphoreValue != entry.numFramesSentForPresentationBase)
                    {
                        const VkResult submitRes =
                            presenter->presentQueue.submit(VK_NULL_HANDLE, presenter->presentSemaphore, entry.numFramesSentForPresentationBase);
                        FFX_ASSERT_MESSAGE_FORMAT(
                            submitRes == VK_SUCCESS, "[composeAndPresent_presenterThread] presentQueue semaphore sync submit failed with error %d", submitRes);
                        if (submitRes != VK_SUCCESS)
                            presenter->lastPresentResult.store(submitRes);
                        else
                            presenter->lastPresentSemaphoreValue = entry.numFramesSentForPresentationBase;
                    }

                    SubmissionSemaphores toWait;
                    toWait.add(presenter->gameSemaphore, entry.gameSemaphoreValue);

                    bool uiSurfaceTransfered =
                        (entry.uiSurface.resource == nullptr) || (presenter->gameQueue.familyIndex == presenter->presentQueue.familyIndex);

                    for (uint32_t frameType = 0; frameType < PacingData::FrameType::Count; frameType++)
                    {
                        const PacingData::FrameInfo& frameInfo = entry.frames[frameType];
                        if (frameInfo.doPresent)
                        {
                            SubmissionSemaphores toSignal;

                            // signal replacement buffer availability
                            // this is the last present of this entry
                            if (frameInfo.presentIndex == entry.replacementBufferSemaphoreSignal)
                            {
                                toSignal.add(presenter->replacementBufferSemaphore, entry.replacementBufferSemaphoreSignal);
                            }

                            // this should be signaled after present, but this cannot be done in Vulkan. Signaling here
                            if (frameInfo.presentIndex != entry.numFramesSentForPresentationBase)
                            {
                                // no need to signal twice
                                toSignal.add(presenter->presentSemaphore, frameInfo.presentIndex);
                            }

                            // acquire command lists before acquiring a swapchain image so pool exhaustion never leaks an acquired image
                            VkCommands*    debugCommandList        = nullptr;
                            VkCommands*    presentCommandList      = nullptr;
                            uint32_t       realSwapchainImageIndex = 0;
                            VkSemaphore    acquireSemaphore        = VK_NULL_HANDLE;
                            const VkResult priorError              = presenter->copySubmitError.load();
                            VkResult       res                     = priorError != VK_SUCCESS
                                               ? priorError
                                               : (acquireCompositeCommandLists(presenter, &entry, presenter->presentQueue, debugCommandList, presentCommandList)
                                                      ? presenter->acquireNextRealImage(realSwapchainImageIndex, acquireSemaphore)
                                                      : VK_ERROR_OUT_OF_POOL_MEMORY);
                            FFX_ASSERT_MESSAGE_FORMAT(priorError != VK_SUCCESS || res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR ||
                                                          res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_NOT_READY || res == VK_TIMEOUT ||
                                                          res == VK_ERROR_OUT_OF_POOL_MEMORY,
                                                      "[composeAndPresent_presenterThread] failed to acquire swapchain image");

                            if (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)
                            {
                                toSignal.add(presenter->frameRenderedSemaphores[realSwapchainImageIndex]);
                                toWait.add(acquireSemaphore);

                                res = compositeSwapChainFrame(presenter,
                                                              &entry,
                                                              (PacingData::FrameType)frameType,
                                                              realSwapchainImageIndex,
                                                              presenter->presentQueue,
                                                              debugCommandList,
                                                              presentCommandList,
                                                              toWait,
                                                              toSignal,
                                                              uiSurfaceTransfered);
                                FFX_ASSERT_MESSAGE_FORMAT(res == VK_SUCCESS, "compositeSwapChainFrame failed with error %d", res);

                                if (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)
                                {
                                    if (frameInfo.presentIndex != entry.numFramesSentForPresentationBase)
                                        presenter->lastPresentSemaphoreValue = frameInfo.presentIndex;

                                    waitForPerformanceCount(previousPresentQpc + frameInfo.presentQpcDelta);
                                    QueryPerformanceCounter(reinterpret_cast<LARGE_INTEGER*>(&previousPresentQpc));

                                    res = presentToSwapChain(presenter,
                                                             realSwapchainImageIndex,
                                                             0,
                                                             static_cast<PacingData::FrameType>(frameType),
                                                             entry.currentFrameID,
                                                             entry.numFramesToPresent);
                                    // VK_SUBOPTIMAL_KHR & VK_ERROR_OUT_OF_DATE_KHR: the swapchain has been recreated
                                    FFX_ASSERT_MESSAGE_FORMAT(res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR || res == VK_ERROR_OUT_OF_DATE_KHR,
                                                              "presentToSwapChain failed with error %d",
                                                              res);
                                }
                                else
                                {
                                    const uint64_t finalIndex = entry.numFramesSentForPresentationBase + entry.numFramesToPresent;
                                    presenter->lastPresentResult.store(res);
                                    finishCopySubmit(presenter, finalIndex, res);
                                    SubmissionSemaphores recoverySignal;
                                    if (presenter->lastPresentSemaphoreValue < finalIndex)
                                        recoverySignal.add(presenter->presentSemaphore, finalIndex);
                                    recoverySignal.add(presenter->compositionSemaphore, finalIndex);
                                    recoverySignal.add(presenter->replacementBufferSemaphore, entry.replacementBufferSemaphoreSignal);
                                    if (presenter->presentQueue.submit(VK_NULL_HANDLE, toWait, recoverySignal) == VK_SUCCESS)
                                        presenter->lastPresentSemaphoreValue = finalIndex;
                                    break;
                                }
                            }
                            else
                            {
                                if (presentCommandList)
                                    presentCommandList->unoccupy();
                                if (debugCommandList)
                                    debugCommandList->unoccupy();

                                // no image has been acquired, just wait on and signal the semaphores
                                // Do not signal a binary semaphore here: no present will wait on it.
                                // just signal the composition semaphore as if composition has been executed
                                toSignal.add(presenter->compositionSemaphore, frameInfo.presentIndex);
                                const VkResult submitRes = presenter->presentQueue.submit(VK_NULL_HANDLE, toWait, toSignal);
                                FFX_ASSERT_MESSAGE_FORMAT(
                                    submitRes == VK_SUCCESS, "[composeAndPresent_presenterThread] presentQueue submit failed with error %d", submitRes);
                                if (submitRes != VK_SUCCESS)
                                    res = submitRes;
                                else if (frameInfo.presentIndex != entry.numFramesSentForPresentationBase)
                                    presenter->lastPresentSemaphoreValue = frameInfo.presentIndex;
                            }
                            // store result to send it back to next queuePresent call
                            presenter->lastPresentResult.store(res);
                        }
                    }

                    // if no frame was presented, we still need to update the semaphore
                    if (toWait.count > 0)
                    {
                        SubmissionSemaphores semaphores;
                        const VkResult       submitRes = presenter->presentQueue.submit(VK_NULL_HANDLE, toWait, semaphores);
                        FFX_ASSERT_MESSAGE_FORMAT(
                            submitRes == VK_SUCCESS, "[composeAndPresent_presenterThread] presentQueue flush submit failed with error %d", submitRes);
                        if (submitRes != VK_SUCCESS)
                            presenter->lastPresentResult.store(submitRes);
                    }

                    const uint64_t numFramesSentForPresentation = entry.numFramesSentForPresentationBase + entry.numFramesToPresent;
                    CompleteCapturePresents(presenter, numFramesSentForPresentation);
                }
            }
        }
    }

    return 0;
}
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
void* composeAndPresent_presenterThread(void* pParam)
{
    FrameinterpolationPresentInfo* presenter = static_cast<FrameinterpolationPresentInfo*>(pParam);

    if (presenter)
    {
        uint64_t previousPresentNs = 0;

        while (!presenter->shutdown)
        {
            pthread_mutex_lock(&presenter->pacerMutex);
            while (!presenter->pacerEventSignaled)
                pthread_cond_wait(&presenter->pacerCond, &presenter->pacerMutex);
            presenter->pacerEventSignaled = false;
            pthread_mutex_unlock(&presenter->pacerMutex);

            if (!presenter->shutdown)
            {
                PacingData entry = presenter->scheduledPresents.take();

                if (entry.numFramesToPresent > 0)
                {
                    bool notifiedTaken = false;
                    auto notifyEntryTaken = [&]() {
                        if (notifiedTaken)
                            return;
                        notifiedTaken = true;
                        {
                            std::lock_guard<std::mutex> takeLock(presenter->entryTakeMutex);
                            if (entry.presentScheduleSequence > presenter->lastTakenPresentSequence)
                                presenter->lastTakenPresentSequence = entry.presentScheduleSequence;
                        }
                        presenter->entryTakeCondition.notify_all();
                    };

                    // we might have dropped entries so have to update here, otherwise we might deadlock
                    // we need to track the latest signaled value to avoid validation warnings
                    if (presenter->lastPresentSemaphoreValue != entry.numFramesSentForPresentationBase)
                    {
                        const VkResult submitRes =
                            presenter->presentQueue.submit(VK_NULL_HANDLE, presenter->presentSemaphore, entry.numFramesSentForPresentationBase);
                        FFX_ASSERT_MESSAGE_FORMAT(
                            submitRes == VK_SUCCESS, "[composeAndPresent_presenterThread] presentQueue semaphore sync submit failed with error %d", submitRes);
                        if (submitRes != VK_SUCCESS)
                            presenter->lastPresentResult.store(submitRes);
                        else
                            presenter->lastPresentSemaphoreValue = entry.numFramesSentForPresentationBase;
                    }

                    SubmissionSemaphores toWait;
                    toWait.add(presenter->gameSemaphore, entry.gameSemaphoreValue);

                    bool uiSurfaceTransfered =
                        (entry.uiSurface.resource == nullptr) || (presenter->gameQueue.familyIndex == presenter->presentQueue.familyIndex);

                    // Source/target cadence is clamped to the current display capability.
                    refreshVsyncAnchor(presenter, entry);
                    if (!FramePacing::shouldHoldPresentUntilP1(presenter->displayExpectedIntervalNs.load(std::memory_order_relaxed)))
                        notifyEntryTaken();

                    const bool asyncPresentPipeline = !IsRenderDocLoaded();
                    VkSemaphore genWaitSem = presenter->interpolationSemaphore;
                    uint64_t genWaitVal = entry.frames[PacingData::FrameType::Interpolated_1].interpolationCompletedSemaphoreValue;
                    uint64_t p1PlannedTargetNs = 0;
                    uint64_t genGpuDoneNs = 0;

                    for (uint32_t frameType = 0; frameType < PacingData::FrameType::Count; frameType++)
                    {
                        const PacingData::FrameInfo& frameInfo = entry.frames[frameType];
                        if (frameInfo.doPresent)
                        {
                            if (!asyncPresentPipeline)
                                waitForNextPresent(presenter, entry, previousPresentNs, frameType);
                            SubmissionSemaphores toSignal;

                            // signal replacement buffer availability
                            // this is the last present of this entry
                            if (frameInfo.presentIndex == entry.replacementBufferSemaphoreSignal)
                            {
                                toSignal.add(presenter->replacementBufferSemaphore, entry.replacementBufferSemaphoreSignal);
                            }

                            // this should be signaled after present, but this cannot be done in Vulkan. Signaling here
                            if (frameInfo.presentIndex != entry.numFramesSentForPresentationBase)
                            {
                                // no need to signal twice
                                toSignal.add(presenter->presentSemaphore, frameInfo.presentIndex);
                            }

                            // acquire command lists before acquiring a swapchain image so pool exhaustion never leaks an acquired image
                            VkCommands* debugCommandList = nullptr;
                            VkCommands* presentCommandList = nullptr;
                            uint32_t realSwapchainImageIndex = 0;
                            VkSemaphore acquireSemaphore = VK_NULL_HANDLE;
                            const VkResult priorError = presenter->copySubmitError.load();
                            VkResult res = priorError != VK_SUCCESS
                                               ? priorError
                                               : (acquireCompositeCommandLists(presenter, &entry, presenter->presentQueue, debugCommandList, presentCommandList)
                                                      ? presenter->acquireNextRealImage(realSwapchainImageIndex, acquireSemaphore)
                                                      : VK_ERROR_OUT_OF_POOL_MEMORY);
                            FFX_ASSERT_MESSAGE_FORMAT(priorError != VK_SUCCESS || res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR ||
                                                          res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_NOT_READY || res == VK_TIMEOUT ||
                                                          res == VK_ERROR_OUT_OF_POOL_MEMORY,
                                                      "[composeAndPresent_presenterThread] failed to acquire swapchain image");

                            const bool acquiredImage = (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR);
                            if (acquiredImage)
                            {
                                toSignal.add(presenter->frameRenderedSemaphores[realSwapchainImageIndex]);
                                toWait.add(acquireSemaphore);

                                res = compositeSwapChainFrame(presenter,
                                                              &entry,
                                                              (PacingData::FrameType)frameType,
                                                              realSwapchainImageIndex,
                                                              presenter->presentQueue,
                                                              debugCommandList,
                                                              presentCommandList,
                                                              toWait,
                                                              toSignal,
                                                              uiSurfaceTransfered);
                                FFX_ASSERT_MESSAGE_FORMAT(res == VK_SUCCESS, "compositeSwapChainFrame failed with error %d", res);

                                if (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)
                                {
                                    if (frameInfo.presentIndex != entry.numFramesSentForPresentationBase)
                                        presenter->lastPresentSemaphoreValue = frameInfo.presentIndex;
                                    if (frameType == PacingData::FrameType::Interpolated_1 && res == VK_SUCCESS)
                                    {
                                        genWaitSem = presenter->compositionSemaphore;
                                        genWaitVal = frameInfo.presentIndex;
                                    }
                                }
                                else
                                {
                                    const uint64_t finalIndex = entry.numFramesSentForPresentationBase + entry.numFramesToPresent;
                                    presenter->lastPresentResult.store(res);
                                    presenter->displayCpuPhaseAnchorNs = 0;
                                    finishCopySubmit(presenter, finalIndex, res);
                                    SubmissionSemaphores recoverySignal;
                                    if (presenter->lastPresentSemaphoreValue < finalIndex)
                                        recoverySignal.add(presenter->presentSemaphore, finalIndex);
                                    recoverySignal.add(presenter->compositionSemaphore, finalIndex);
                                    recoverySignal.add(presenter->replacementBufferSemaphore, entry.replacementBufferSemaphoreSignal);
                                    if (presenter->presentQueue.submit(VK_NULL_HANDLE, toWait, recoverySignal) == VK_SUCCESS)
                                        presenter->lastPresentSemaphoreValue = finalIndex;
                                    break;
                                }
                            }
                            else
                            {
                                if (presentCommandList)
                                    presentCommandList->unoccupy();
                                if (debugCommandList)
                                    debugCommandList->unoccupy();

                                // no image has been acquired, just wait on and signal the semaphores
                                // Do not signal a binary semaphore here: no present will wait on it.
                                // just signal the composition semaphore as if composition has been executed
                                toSignal.add(presenter->compositionSemaphore, frameInfo.presentIndex);
                                const VkResult submitRes = presenter->presentQueue.submit(VK_NULL_HANDLE, toWait, toSignal);
                                FFX_ASSERT_MESSAGE_FORMAT(
                                    submitRes == VK_SUCCESS, "[composeAndPresent_presenterThread] presentQueue submit failed with error %d", submitRes);
                                if (submitRes != VK_SUCCESS)
                                    res = submitRes;
                                else
                                {
                                    if (frameInfo.presentIndex != entry.numFramesSentForPresentationBase)
                                        presenter->lastPresentSemaphoreValue = frameInfo.presentIndex;
                                    if (frameType == PacingData::FrameType::Interpolated_1)
                                    {
                                        genWaitSem = presenter->compositionSemaphore;
                                        genWaitVal = frameInfo.presentIndex;
                                    }
                                }
                            }

                            uint64_t desiredPresentTime = 0;
                            if (asyncPresentPipeline)
                            {
                                if (frameType == PacingData::FrameType::Real && genWaitVal > 0 && !genGpuDoneNs)
                                {
                                    // Discount OS thread wakeup latency after vkWaitSemaphores so near-boundary GPU completions do not falsely slip a VSync slot.
                                    const uint64_t wakeupMarginNs = FramePacing::semaphoreWakeupMarginNs(presenter->displayRefreshDurationNs.load());
                                    waitForSemaphoreValue(presenter->device, genWaitSem, genWaitVal);
                                    const uint64_t wakeNs = getPerformanceCountNow();
                                    genGpuDoneNs = wakeNs > wakeupMarginNs ? wakeNs - wakeupMarginNs : 0;
                                }
                                desiredPresentTime = waitForNextPresent(presenter, entry, previousPresentNs, frameType, true, &p1PlannedTargetNs, genGpuDoneNs);
                                if (frameType == PacingData::FrameType::Interpolated_1 && genWaitVal > 0 &&
                                    waitForSemaphoreValue(presenter->device, genWaitSem, genWaitVal, 0))
                                {
                                    genGpuDoneNs = getPerformanceCountNow();
                                }
                            }

                            if (acquiredImage && (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR))
                            {
                                const uint64_t submitted = getPerformanceCountNow();
                                res = presentToSwapChain(presenter,
                                                         realSwapchainImageIndex,
                                                         desiredPresentTime,
                                                         static_cast<PacingData::FrameType>(frameType),
                                                         entry.currentFrameID,
                                                         entry.numFramesToPresent);
                                // VK_SUBOPTIMAL_KHR & VK_ERROR_OUT_OF_DATE_KHR: the swapchain has been recreated
                                FFX_ASSERT_MESSAGE_FORMAT(res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR || res == VK_ERROR_OUT_OF_DATE_KHR,
                                                          "presentToSwapChain failed with error %d",
                                                          res);

                                if (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)
                                    previousPresentNs = submitted;
                                presenter->lastPresentResult.store(res);
                                if (frameType == PacingData::FrameType::Interpolated_1)
                                    notifyEntryTaken();
                            }
                            else
                            {
                                presenter->lastPresentResult.store(res);
                            }
                            if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR)
                                presenter->displayCpuPhaseAnchorNs = 0;
                        }
                        else if (frameType == PacingData::FrameType::Real && asyncPresentPipeline && genWaitVal > 0 && !genGpuDoneNs)
                        {
                            waitForSemaphoreValue(presenter->device, genWaitSem, genWaitVal);
                        }
                    }

                    // if no frame was presented, we still need to update the semaphore
                    if (toWait.count > 0)
                    {
                        SubmissionSemaphores semaphores;
                        const VkResult submitRes = presenter->presentQueue.submit(VK_NULL_HANDLE, toWait, semaphores);
                        FFX_ASSERT_MESSAGE_FORMAT(
                            submitRes == VK_SUCCESS, "[composeAndPresent_presenterThread] presentQueue flush submit failed with error %d", submitRes);
                        if (submitRes != VK_SUCCESS)
                            presenter->lastPresentResult.store(submitRes);
                    }

                    const uint64_t numFramesSentForPresentation = entry.numFramesSentForPresentationBase + entry.numFramesToPresent;
                    notifyEntryTaken();
                    CompleteCapturePresents(presenter, numFramesSentForPresentation);
                }
            }
        }
    }

    return 0;
}
#endif

#ifdef FFX_PLATFORM_WINDOWS
DWORD WINAPI interpolationThread(LPVOID param)
{
    FrameinterpolationPresentInfo* presenter = static_cast<FrameinterpolationPresentInfo*>(param);

    if (presenter)
    {
        HANDLE presenterThreadHandle = NULL;
        if (presenter->compositionMode == FGSwapchainCompositionMode::eComposeOnPresentQueue)
        {
            presenterThreadHandle = CreateThread(nullptr, 0, composeAndPresent_presenterThread, param, 0, nullptr);
        }
        else if (presenter->compositionMode == FGSwapchainCompositionMode::eComposeOnGameQueue)
        {
            presenterThreadHandle = CreateThread(nullptr, 0, copyAndPresent_presenterThread, param, 0, nullptr);
        }

        FFX_ASSERT(presenterThreadHandle != NULL);

        if (presenterThreadHandle != 0)
        {
            SetThreadPriority(presenterThreadHandle, THREAD_PRIORITY_HIGHEST);
            SetThreadDescription(presenterThreadHandle, L"AMD FSR Presenter Thread");

            SimpleMovingAverage<10, double> frameTime{};
            int64_t                         previousQpc = 0;

            while (!presenter->shutdown)
            {
                WaitForSingleObject(presenter->presentEvent, INFINITE);

                if (!presenter->shutdown)
                {
                    EnterCriticalSection(&presenter->scheduledFrameCriticalSection);

                    PacingData entry = presenter->scheduledInterpolations;
                    presenter->scheduledInterpolations.invalidate();

                    LeaveCriticalSection(&presenter->scheduledFrameCriticalSection);

                    const uint64_t currentInterpolationSemaphoreValue =
                        (std::max)(entry.frames[PacingData::FrameType::Interpolated_1].interpolationCompletedSemaphoreValue,
                                   entry.frames[PacingData::FrameType::Real].interpolationCompletedSemaphoreValue);
                    waitForSemaphoreValue(presenter->device, presenter->interpolationSemaphore, currentInterpolationSemaphoreValue);
                    SetEvent(presenter->interpolationEvent);  // unlocks the queuePresent method

                    int64_t currentQpc = 0;
                    QueryPerformanceCounter(reinterpret_cast<LARGE_INTEGER*>(&currentQpc));

                    const double deltaQpc = double(currentQpc - previousQpc) * (previousQpc > 0);
                    previousQpc           = currentQpc;

                    // reset pacing averaging if delta > 10 fps,
                    int64_t qpcFrequency;
                    QueryPerformanceFrequency(reinterpret_cast<LARGE_INTEGER*>(&qpcFrequency));
                    const float fTimeoutInSeconds       = 0.1f;
                    double      deltaQpcResetThreashold = double(qpcFrequency * fTimeoutInSeconds);
                    if ((deltaQpc > deltaQpcResetThreashold) || presenter->resetTimer)
                    {
                        frameTime.reset();
                    }
                    else
                    {
                        frameTime.update(deltaQpc);
                    }

                    // set presentation time: reduce based on variance and subract safety margin so we don't lock on a framerate lower than necessary
                    int64_t       qpcSafetyMargin = int64_t(qpcFrequency * presenter->safetyMarginInSec);
                    const int64_t conservativeAvg = int64_t(frameTime.getAverage() * 0.5 - frameTime.getVariance() * presenter->varianceFactor);
                    const int64_t deltaToUse      = conservativeAvg > qpcSafetyMargin ? (conservativeAvg - qpcSafetyMargin) : 0;
                    for (PacingData::FrameInfo& frameInfo : entry.frames)
                    {
                        frameInfo.presentQpcDelta      = deltaToUse;
                        frameInfo.frameTimeQpc         = static_cast<uint64_t>(deltaQpc);
                        frameInfo.frameTimeAverageQpc  = static_cast<uint64_t>(frameTime.getAverage());
                        frameInfo.frameTimeVarianceQpc = static_cast<uint64_t>(frameTime.getVariance());
                    }

                    // schedule presents
                    EnterCriticalSection(&presenter->scheduledFrameCriticalSection);
                    presenter->scheduledPresents = entry;
                    LeaveCriticalSection(&presenter->scheduledFrameCriticalSection);
                    SetEvent(presenter->pacerEvent);
                }
            }

            // signal event to allow thread to finish
            SetEvent(presenter->pacerEvent);
            WaitForSingleObject(presenterThreadHandle, INFINITE);
            SafeCloseHandle(presenterThreadHandle);
        }
    }

    return 0;
}
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
void* interpolationThread(void* param)
{
    FrameinterpolationPresentInfo* presenter = static_cast<FrameinterpolationPresentInfo*>(param);

    if (presenter)
    {
        pthread_t presenterThreadHandle = 0;

        if (presenter->compositionMode == FGSwapchainCompositionMode::eComposeOnPresentQueue)
        {
            pthread_create(&presenterThreadHandle, nullptr, composeAndPresent_presenterThread, param);
        }
        else if (presenter->compositionMode == FGSwapchainCompositionMode::eComposeOnGameQueue)
        {
            pthread_create(&presenterThreadHandle, nullptr, copyAndPresent_presenterThread, param);
        }

        FFX_ASSERT(presenterThreadHandle != 0);

        if (presenterThreadHandle != 0)
        {
            struct sched_param sch_params;
            sch_params.sched_priority = sched_get_priority_max(SCHED_FIFO);
            pthread_setschedparam(presenterThreadHandle, SCHED_FIFO, &sch_params);
            pthread_setname_np(presenterThreadHandle, "Presenter");

            SimpleMovingAverage<10, double> frameTime{};

            while (!presenter->shutdown)
            {
                pthread_mutex_lock(&presenter->presentMutex);
                while (!presenter->presentEventSignaled)
                    pthread_cond_wait(&presenter->presentCond, &presenter->presentMutex);
                presenter->presentEventSignaled = false;
                pthread_mutex_unlock(&presenter->presentMutex);

                if (!presenter->shutdown)
                {
                    PacingData entry = presenter->scheduledInterpolations.take();
                    const uint64_t currentInterpolationSemaphoreValue =
                        (std::max)(entry.frames[PacingData::FrameType::Interpolated_1].interpolationCompletedSemaphoreValue,
                                   entry.frames[PacingData::FrameType::Real].interpolationCompletedSemaphoreValue);

                    const bool asyncPresentSchedule = presenter->compositionMode == FGSwapchainCompositionMode::eComposeOnPresentQueue && !IsRenderDocLoaded();
                    uint64_t scheduledSequence = 0;
                    if (asyncPresentSchedule && entry.numFramesToPresent > 0)
                    {
                        scheduledSequence = ++presenter->nextPresentScheduleSequence;
                        entry.presentScheduleSequence = scheduledSequence;
                        updateFramePacing(presenter, entry, frameTime);
                        schedulePacingEntry(presenter, presenter->scheduledPresents, entry, "present");

                        pthread_mutex_lock(&presenter->pacerMutex);
                        presenter->pacerEventSignaled = true;
                        pthread_cond_signal(&presenter->pacerCond);
                        pthread_mutex_unlock(&presenter->pacerMutex);
                    }

                    // Wait for this frame's GPU work (including reset frames where only Real is
                    // presented) before releasing queuePresent() for the next frame. Keeping
                    // RHI - GPU <= 1 prevents UE5's pipelined Game/Render threads from outrunning
                    // deferred resource deletion (GPU UAF / VK_ERROR_DEVICE_LOST) or exhausting
                    // the composite command pool during single-frame GPU stalls.
                    waitForSemaphoreValue(presenter->device, presenter->interpolationSemaphore, currentInterpolationSemaphoreValue);

                    if (asyncPresentSchedule && entry.numFramesToPresent > 0)
                    {
                        std::unique_lock<std::mutex> takeLock(presenter->entryTakeMutex);
                        presenter->entryTakeCondition.wait(takeLock, [&]() {
                            return presenter->shutdown.load(std::memory_order_acquire) || presenter->lastTakenPresentSequence >= scheduledSequence;
                        });
                    }

                    pthread_mutex_lock(&presenter->interpolationMutex);
                    presenter->interpolationEventSignaled = true;
                    pthread_cond_signal(&presenter->interpolationCond);
                    pthread_mutex_unlock(&presenter->interpolationMutex);

                    if (entry.numFramesToPresent == 0 || asyncPresentSchedule)
                        continue;
                    updateFramePacing(presenter, entry, frameTime);
                    // schedule presents
                    schedulePacingEntry(presenter, presenter->scheduledPresents, entry, "present");

                    pthread_mutex_lock(&presenter->pacerMutex);
                    presenter->pacerEventSignaled = true;
                    pthread_cond_signal(&presenter->pacerCond);
                    pthread_mutex_unlock(&presenter->pacerMutex);
                }
            }

            // signal event to allow thread to finish
            pthread_mutex_lock(&presenter->pacerMutex);
            presenter->pacerEventSignaled = true;
            pthread_cond_signal(&presenter->pacerCond);
            pthread_mutex_unlock(&presenter->pacerMutex);

            pthread_join(presenterThreadHandle, nullptr);
        }
    }

    return 0;
}
#endif
//////////////////////////////////////////////
/// FrameInterpolationSwapChainVK
//////////////////////////////////////////////

FrameInterpolationSwapChainVK::FrameInterpolationSwapChainVK()
{
    for (uint32_t i = 0; i < FFX_FRAME_INTERPOLATION_SWAP_CHAIN_MAX_BUFFER_COUNT; ++i)
    {
        presentInfo.realSwapchainImages[i]     = VK_NULL_HANDLE;
        presentInfo.frameRenderedSemaphores[i] = VK_NULL_HANDLE;
    }
    for (uint32_t i = 0; i < FFX_FRAME_INTERPOLATION_SWAP_CHAIN_MAX_ACQUIRE_SEMAPHORE_COUNT; ++i)
    {
        presentInfo.acquireSemaphores[i] = VK_NULL_HANDLE;
    }
#if defined(FFX_PLATFORM_ANDROID) || defined(FFX_PLATFORM_LINUX)
    pthread_mutex_init(&presentInfo.presentMutex, nullptr);
    pthread_cond_init(&presentInfo.presentCond, nullptr);
    pthread_mutex_init(&presentInfo.interpolationMutex, nullptr);
    pthread_cond_init(&presentInfo.interpolationCond, nullptr);
    pthread_mutex_init(&presentInfo.swapchainMutex, nullptr);
    pthread_mutex_init(&presentInfo.pacerMutex, nullptr);
    pthread_cond_init(&presentInfo.pacerCond, nullptr);
    presentInfo.presentEventSignaled       = false;
    presentInfo.interpolationEventSignaled = true;  // match Windows CreateEvent(TRUE): first queuePresent must not block
    presentInfo.pacerEventSignaled         = false;
    posixSyncInitialized                   = true;
#endif
}

FrameInterpolationSwapChainVK::~FrameInterpolationSwapChainVK()
{
    killPresenterThread();
    cleanupCpuSyncResources();
}

void FrameInterpolationSwapChainVK::setAllocationCallbacks(const VkAllocationCallbacks* pAllocator)
{
    if (pAllocator != nullptr)
    {
        allocationCallbacks    = *pAllocator;
        hasAllocationCallbacks = true;
    }
    else
    {
        allocationCallbacks    = {};
        hasAllocationCallbacks = false;
    }
}

const VkAllocationCallbacks* FrameInterpolationSwapChainVK::getAllocationCallbacks() const
{
    return hasAllocationCallbacks ? &allocationCallbacks : nullptr;
}

void FrameInterpolationSwapChainVK::setRetiredSwapchain(VkSwapchainKHR swapchain)
{
    retiredSwapchain = swapchain;
}

VkResult FrameInterpolationSwapChainVK::acquireNextImage(
    VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* pImageIndex)
{
    // this should always be the case
    if (semaphore == VK_NULL_HANDLE && fence == VK_NULL_HANDLE)
        return VK_INCOMPLETE;
    if (pImageIndex == nullptr)
        return VK_INCOMPLETE;
    if (const VkResult failure = presentInfo.copySubmitError.load(); failure != VK_SUCCESS)
        return failure;

#ifdef FFX_PLATFORM_WINDOWS
    EnterCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_lock(&criticalSection);
#endif

    *pImageIndex = (uint32_t)(acquiredCount % gameBufferCount);

    if (replacementSwapBuffers[*pImageIndex].image == VK_NULL_HANDLE)
    {
#ifdef FFX_PLATFORM_WINDOWS
        LeaveCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
        pthread_mutex_unlock(&criticalSection);
#endif
        return VK_ERROR_SURFACE_LOST_KHR;
    }

    // limit the acquired count
    if (acquiredCount > presentCount && (acquiredCount - presentCount) >= gameBufferCount)
    {
#ifdef FFX_PLATFORM_WINDOWS
        LeaveCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
        pthread_mutex_unlock(&criticalSection);
#endif
        return VK_NOT_READY;
    }

    SubmissionSemaphores toWait;
    SubmissionSemaphores toSignal;

    toWait.add(presentInfo.replacementBufferSemaphore, replacementSwapBuffers[*pImageIndex].availabilitySemaphoreValue);

    if (semaphore != VK_NULL_HANDLE)
        toSignal.add(semaphore);  // not a timeline semaphore

    VkResult res = waitForCopySubmit(presentInfo, replacementSwapBuffers[*pImageIndex].availabilitySemaphoreValue, timeout);
    if (res == VK_SUCCESS && replacementSwapBuffers[*pImageIndex].ownedByPresentQueue)
    {
        auto reacquireList = presentInfo.commandPool.get(presentInfo.device, presentInfo.gameQueue, "reacquireReplacementList");
        if (reacquireList != nullptr)
        {
            const ImageState ReplacementBufferTransferState = getReplacementBufferTransferState(presentInfo);
            VkCommandBuffer  cmd                            = reacquireList->reset();

            ImageBarrierHelper acquireBarriers;
            acquireBarriers.add(replacementSwapBuffers[*pImageIndex].image,
                                0,
                                0,
                                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                presentInfo.presentQueue.familyIndex,
                                presentInfo.gameQueue.familyIndex);
            acquireBarriers.record(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

            ImageBarrierHelper layoutBarriers;
            layoutBarriers.add(replacementSwapBuffers[*pImageIndex].image,
                               0,
                               ReplacementBufferTransferState.accessMask,
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               ReplacementBufferTransferState.layout);
            layoutBarriers.record(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

            res = reacquireList->execute(toWait, toSignal, fence);
            if (res == VK_SUCCESS)
                replacementSwapBuffers[*pImageIndex].ownedByPresentQueue = false;
        }
        else
        {
            res = VK_ERROR_OUT_OF_POOL_MEMORY;
        }
    }
    else if (res == VK_SUCCESS)
    {
        res = imageAcquireQueue.submit(VK_NULL_HANDLE, toWait, toSignal, fence);
    }

    if (res == VK_SUCCESS)
        ++acquiredCount;
#ifdef FFX_PLATFORM_WINDOWS
    LeaveCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_unlock(&criticalSection);
#endif
    return res;
}

// structure holding all the structures that can extend VkSwapchainCreateInfoKHR
struct SwapchainCreationInfo
{
    VkSwapchainCreateInfoKHR swapchain;

    VkImageCompressionControlEXT imageCompressionControl;
    VkImageFormatListCreateInfo  imageFormatList;
#ifdef FFX_PLATFORM_WINDOWS
    VkSurfaceFullScreenExclusiveInfoEXT      surfaceFullScreenExclusive;
    VkSurfaceFullScreenExclusiveWin32InfoEXT surfaceFullScreenExclusiveWin32;
#endif
    VkSwapchainCounterCreateInfoEXT          swapchainCounter;
    VkSwapchainDisplayNativeHdrCreateInfoAMD swapchainDisplayNativeHdr;
    VkSwapchainPresentModesCreateInfoEXT     swapchainPresentModes;
};

#define FFX_USE_PNEXT_AS_IS(name, type)                                                 \
    realSwapchainCreateInfo.name            = *reinterpret_cast<const type*>(pCurrent); \
    realSwapchainCreateInfo.name.pNext      = realSwapchainCreateInfo.swapchain.pNext;  \
    realSwapchainCreateInfo.swapchain.pNext = &realSwapchainCreateInfo.name;

VkResult getRealSwapchainCreateInfo(const VkSwapchainCreateInfoKHR* pCreateInfo, SwapchainCreationInfo& realSwapchainCreateInfo)
{
    // fix VkSwapchainCreateInfoKHR
    realSwapchainCreateInfo.swapchain       = *pCreateInfo;
    realSwapchainCreateInfo.swapchain.pNext = nullptr;

    realSwapchainCreateInfo.swapchain.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    realSwapchainCreateInfo.swapchain.imageSharingMode      = VK_SHARING_MODE_EXCLUSIVE;
    realSwapchainCreateInfo.swapchain.queueFamilyIndexCount = 0;
    realSwapchainCreateInfo.swapchain.pQueueFamilyIndices   = nullptr;

    const VkBaseInStructure* pCurrent = reinterpret_cast<const VkBaseInStructure*>(pCreateInfo);
    while (pCurrent->pNext != nullptr)
    {
        pCurrent = pCurrent->pNext;
        switch (pCurrent->sType)
        {
        case VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT:
            FFX_USE_PNEXT_AS_IS(imageCompressionControl, VkImageCompressionControlEXT);
            break;
        case VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO:
            FFX_USE_PNEXT_AS_IS(imageFormatList, VkImageFormatListCreateInfo);
            break;
        case VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT:
#ifdef FFX_PLATFORM_WINDOWS
            realSwapchainCreateInfo.surfaceFullScreenExclusive = *reinterpret_cast<const VkSurfaceFullScreenExclusiveInfoEXT*>(pCurrent);
            realSwapchainCreateInfo.surfaceFullScreenExclusive.pNext =
                const_cast<void*>(realSwapchainCreateInfo.swapchain.pNext);  // because pNext is void* instead of const void* in vulkan header
            realSwapchainCreateInfo.swapchain.pNext = &realSwapchainCreateInfo.surfaceFullScreenExclusive;
#endif
            break;
        case VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_WIN32_INFO_EXT:
#ifdef FFX_PLATFORM_WINDOWS
            FFX_USE_PNEXT_AS_IS(surfaceFullScreenExclusiveWin32, VkSurfaceFullScreenExclusiveWin32InfoEXT);
#endif
            break;
        case VK_STRUCTURE_TYPE_SWAPCHAIN_COUNTER_CREATE_INFO_EXT:
            FFX_USE_PNEXT_AS_IS(swapchainCounter, VkSwapchainCounterCreateInfoEXT);
            break;
        case VK_STRUCTURE_TYPE_SWAPCHAIN_DISPLAY_NATIVE_HDR_CREATE_INFO_AMD:
            FFX_USE_PNEXT_AS_IS(swapchainDisplayNativeHdr, VkSwapchainDisplayNativeHdrCreateInfoAMD);
            break;
        case VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_EXT:
            FFX_USE_PNEXT_AS_IS(swapchainPresentModes, VkSwapchainPresentModesCreateInfoEXT);
            break;
        default:
            FFX_ASSERT_MESSAGE_FORMAT(false, "Swapchain creation structure extension %d not supported", pCurrent->sType);
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    }

#if defined(FFX_PLATFORM_ANDROID)
    // Keep Android real swapchain request within current SDK image-array capacity.
    // This avoids a create-time request that guarantees init-time rejection.
    realSwapchainCreateInfo.swapchain.minImageCount =
        std::min<uint32_t>(realSwapchainCreateInfo.swapchain.minImageCount, FFX_FRAME_INTERPOLATION_SWAP_CHAIN_MAX_BUFFER_COUNT);
#endif

    return VK_SUCCESS;
}

VkResult FrameInterpolationSwapChainVK::init(const VkSwapchainCreateInfoKHR* pCreateInfo, const VkFrameInterpolationInfoFFX* pFrameInterpolationInfo)
{
    if (pFrameInterpolationInfo == nullptr || pCreateInfo == nullptr)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (pFrameInterpolationInfo->device == VK_NULL_HANDLE || pFrameInterpolationInfo->physicalDevice == VK_NULL_HANDLE)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (pCreateInfo->minImageCount > FFX_FRAME_INTERPOLATION_SWAP_CHAIN_MAX_BUFFER_COUNT)
    {
        NGLayerLog(NGLayerLogLevel::Error,
                   "[FISwapchain] Requested image count %u exceeds maximum supported count %u",
                   pCreateInfo->minImageCount,
                   FFX_FRAME_INTERPOLATION_SWAP_CHAIN_MAX_BUFFER_COUNT);
        return VK_ERROR_INITIALIZATION_FAILED;
    }

#if FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    {
        const std::lock_guard<std::mutex> lock(pacingInitializationMutex);
        presentInfo.framePacingMode = initialFramePacingMode;
        presentInfo.targetOutputHz  = initialTargetOutputHz;
    }
#endif

    VkDevice device            = pFrameInterpolationInfo->device;
    presentInfo.device         = device;
    presentInfo.physicalDevice = pFrameInterpolationInfo->physicalDevice;
    if (!hasAllocationCallbacks)
        setAllocationCallbacks(pFrameInterpolationInfo->pAllocator);
    const VkAllocationCallbacks* pAllocator = getAllocationCallbacks();

    DebugNameSetter debugNameSetter(device);

    // create semaphores
    VkSemaphoreTypeCreateInfo semaphoreTypeCreateInfo = {};
    semaphoreTypeCreateInfo.sType                     = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    semaphoreTypeCreateInfo.pNext                     = nullptr;
    semaphoreTypeCreateInfo.semaphoreType             = VK_SEMAPHORE_TYPE_TIMELINE;
    semaphoreTypeCreateInfo.initialValue              = 0;

    VkSemaphoreCreateInfo semaphoreCreateInfo = {};
    semaphoreCreateInfo.sType                 = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    semaphoreCreateInfo.pNext                 = &semaphoreTypeCreateInfo;
    semaphoreCreateInfo.flags                 = 0;

    auto createSemaphore = [device, &semaphoreCreateInfo, &debugNameSetter](
                               VkSemaphore& semaphore, const char* name, const VkAllocationCallbacks* pAllocator = nullptr) {
        VkResult res = FiVulkanWrapper().vkCreateSemaphore(device, &semaphoreCreateInfo, pAllocator, &semaphore);

        if (res == VK_SUCCESS)
            debugNameSetter.setDebugName(semaphore, VK_OBJECT_TYPE_SEMAPHORE, name);  // it's fine if this fails

        return res;
    };

    auto createSemaphoreFormat = [device, &semaphoreCreateInfo, &debugNameSetter](
                                     VkSemaphore& semaphore, const char* name, uint32_t i, const VkAllocationCallbacks* pAllocator = nullptr) {
        VkResult res = FiVulkanWrapper().vkCreateSemaphore(device, &semaphoreCreateInfo, pAllocator, &semaphore);

        if (res == VK_SUCCESS)
            debugNameSetter.setDebugName(semaphore, VK_OBJECT_TYPE_SEMAPHORE, name, i);  // it's fine if this fails

        return res;
    };

    VkResult res = VK_SUCCESS;
    res          = createSemaphore(presentInfo.gameSemaphore, "AMD FSR GameSemaphore");
    EXIT_ON_VKRESULT_NOT_SUCCESS(res);
    res = createSemaphore(presentInfo.interpolationSemaphore, "AMD FSR InterpolationSemaphore");
    EXIT_ON_VKRESULT_NOT_SUCCESS(res);
    res = createSemaphore(presentInfo.presentSemaphore, "AMD FSR PresentSemaphore");
    EXIT_ON_VKRESULT_NOT_SUCCESS(res);
    res = createSemaphore(presentInfo.replacementBufferSemaphore, "AMD FSR ReplacementBufferSemaphore");
    EXIT_ON_VKRESULT_NOT_SUCCESS(res);
    res = createSemaphore(presentInfo.compositionSemaphore, "AMD FSR CompositionSemaphore");
    EXIT_ON_VKRESULT_NOT_SUCCESS(res);

    // create non-timeline semaphores
    semaphoreCreateInfo.pNext = nullptr;

    for (uint32_t i = 0; i < FFX_FRAME_INTERPOLATION_SWAP_CHAIN_MAX_ACQUIRE_SEMAPHORE_COUNT; ++i)
    {
        res = createSemaphoreFormat(presentInfo.acquireSemaphores[i], "AMD FSR AcquireSemaphore %d", i);
        EXIT_ON_VKRESULT_NOT_SUCCESS(res);
    }

    // queues
    loggedUnsupportedPresentPNext.store(false, std::memory_order_relaxed);
    presentInfo.gameQueue.bind(presentInfo.device, pFrameInterpolationInfo->gameQueue);
    presentInfo.interpolationQueue = presentInfo.gameQueue;
    presentInfo.asyncComputeQueue.bind(presentInfo.device, pFrameInterpolationInfo->asyncComputeQueue);
    presentInfo.presentQueue.bind(presentInfo.device, pFrameInterpolationInfo->presentQueue);
    imageAcquireQueue.bind(presentInfo.device, pFrameInterpolationInfo->imageAcquireQueue);

    // There is no blanket rejection of aliased queue roles here. Participating SDK
    // submits/presents share a per-handle mutex; queue capability and composition-path
    // requirements still apply, as does caller synchronization of other queue access.

    if (presentInfo.presentQueue.queue != presentInfo.gameQueue.queue)
        debugNameSetter.setDebugName(presentInfo.presentQueue.queue, VK_OBJECT_TYPE_QUEUE, "AMD FSR PresentQueue");
    debugNameSetter.setDebugName(presentInfo.asyncComputeQueue.queue, VK_OBJECT_TYPE_QUEUE, "AMD FSR AsyncComputeQueue");
    debugNameSetter.setDebugName(imageAcquireQueue.queue, VK_OBJECT_TYPE_QUEUE, "AMD FSR ImageAcquireQueue");

    // check the mode
    const uint32_t cMaxQueueFamilyCount = 16;
    uint32_t       queueFamilyCount     = 0;
    FiVulkanWrapper().vkGetPhysicalDeviceQueueFamilyProperties(presentInfo.physicalDevice, &queueFamilyCount, nullptr);

    uint32_t maxFamilyIndex = presentInfo.presentQueue.familyIndex;
    maxFamilyIndex          = maxFamilyIndex > presentInfo.gameQueue.familyIndex ? maxFamilyIndex : presentInfo.gameQueue.familyIndex;
    maxFamilyIndex          = maxFamilyIndex > presentInfo.asyncComputeQueue.familyIndex ? maxFamilyIndex : presentInfo.asyncComputeQueue.familyIndex;
    maxFamilyIndex          = maxFamilyIndex > imageAcquireQueue.familyIndex ? maxFamilyIndex : imageAcquireQueue.familyIndex;

    if (maxFamilyIndex >= queueFamilyCount || queueFamilyCount > cMaxQueueFamilyCount)
        return VK_ERROR_INITIALIZATION_FAILED;

    VkQueueFamilyProperties properties[cMaxQueueFamilyCount];
    queueFamilyCount = maxFamilyIndex + 1;
    FiVulkanWrapper().vkGetPhysicalDeviceQueueFamilyProperties(presentInfo.physicalDevice, &queueFamilyCount, properties);

    if (presentInfo.presentQueue.familyIndex >= queueFamilyCount)
        return VK_ERROR_INITIALIZATION_FAILED;

    const VkQueueFamilyProperties presentQueueProperties = properties[presentInfo.presentQueue.familyIndex];
    VkBool32                      supportsPresent        = VK_FALSE;
    res                                                  = FiVulkanWrapper().vkGetPhysicalDeviceSurfaceSupportKHR(
        presentInfo.physicalDevice, presentInfo.presentQueue.familyIndex, pCreateInfo->surface, &supportsPresent);
    EXIT_ON_VKRESULT_NOT_SUCCESS(res);

    if (supportsPresent == VK_FALSE)
        return VK_ERROR_INITIALIZATION_FAILED;

    if (HAS_FLAG(presentQueueProperties.queueFlags, VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
    {
        presentInfo.compositionMode = FGSwapchainCompositionMode::eComposeOnPresentQueue;
    }
    else if (HAS_FLAG(presentQueueProperties.queueFlags, VK_QUEUE_GRAPHICS_BIT) || HAS_FLAG(presentQueueProperties.queueFlags, VK_QUEUE_COMPUTE_BIT) ||
             HAS_FLAG(presentQueueProperties.queueFlags, VK_QUEUE_TRANSFER_BIT))
    {
        presentInfo.compositionMode = FGSwapchainCompositionMode::eComposeOnGameQueue;
    }
    else
    {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    // force if there is an override
    switch (pFrameInterpolationInfo->compositionMode)
    {
    case VK_COMPOSITION_MODE_GAME_QUEUE_FFX:
        presentInfo.compositionMode = FGSwapchainCompositionMode::eComposeOnGameQueue;
        break;
    case VK_COMPOSITION_MODE_PRESENT_QUEUE_FFX:
        presentInfo.compositionMode = FGSwapchainCompositionMode::eComposeOnPresentQueue;
        break;
    default:
        break;
    }

    // check other queues
    const VkQueueFamilyProperties gameQueueProperties = properties[presentInfo.gameQueue.familyIndex];
    if (!HAS_FLAG(gameQueueProperties.queueFlags, VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
        return VK_ERROR_INITIALIZATION_FAILED;
    if (presentInfo.asyncComputeQueue.queue != VK_NULL_HANDLE)
    {
        const VkQueueFamilyProperties asyncComputeQueueProperties = properties[presentInfo.asyncComputeQueue.familyIndex];
        if (!HAS_FLAG(asyncComputeQueueProperties.queueFlags, VK_QUEUE_COMPUTE_BIT))
            return VK_ERROR_INITIALIZATION_FAILED;
    }

#ifdef FFX_PLATFORM_WINDOWS
    InitializeCriticalSection(&criticalSection);
    InitializeCriticalSection(&criticalSectionUpdateConfig);
    InitializeCriticalSection(&presentInfo.scheduledFrameCriticalSection);
    InitializeCriticalSection(&presentInfo.swapchainCriticalSection);
    criticalSectionsInitialized = true;

    presentInfo.presentEvent       = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    presentInfo.interpolationEvent = CreateEvent(nullptr, FALSE, TRUE, nullptr);
    presentInfo.pacerEvent         = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    if (!presentInfo.presentEvent || !presentInfo.interpolationEvent || !presentInfo.pacerEvent)
        return VK_ERROR_INITIALIZATION_FAILED;
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    // The constructor initializes these synchronization primitives so failed
    // initialization can still be safely unwound through destroySwapchain().
#endif

    // create the real swapchain
    SwapchainCreationInfo realSwapchainCreateInfo;
    res = getRealSwapchainCreateInfo(pCreateInfo, realSwapchainCreateInfo);
    EXIT_ON_VKRESULT_NOT_SUCCESS(res);

    res = FiVulkanWrapper().vkCreateSwapchainKHR(device, &realSwapchainCreateInfo.swapchain, pAllocator, &presentInfo.realSwapchain);
    EXIT_ON_VKRESULT_NOT_SUCCESS(res);

#if defined(FFX_PLATFORM_ANDROID) || defined(FFX_PLATFORM_LINUX)
    NGLayerLog(NGLayerLogLevel::Info,
               "[FISwapchain] Frame pacing mode=%u (0=source-target, 1=feedback, 2=relative-delay); targetHz=%u",
               presentInfo.framePacingMode,
               presentInfo.targetOutputHz);

    // Load optional display-timing functions for CPU pacing and diagnostics.
    {
        const uint32_t configuredTargetHz = presentInfo.targetOutputHz;
        // Vulkan vkGetDeviceProcAddr returns type-erased PFN_vkVoidFunction pointers that must be cast to each extension command's PFN_vk* signature.
        auto pfnRefresh =
            reinterpret_cast<PFN_vkGetRefreshCycleDurationGOOGLE>(FiVulkanWrapper().vkGetDeviceProcAddr(device, "vkGetRefreshCycleDurationGOOGLE"));
        presentInfo.pfnGetRefreshCycleDuration = pfnRefresh;
        presentInfo.pfnGetPastPresentationTiming =
            reinterpret_cast<PFN_vkGetPastPresentationTimingGOOGLE>(FiVulkanWrapper().vkGetDeviceProcAddr(device, "vkGetPastPresentationTimingGOOGLE"));
        if (pfnRefresh)
        {
            VkRefreshCycleDurationGOOGLE refreshCycle{};
            const VkResult               refreshResult = pfnRefresh(device, presentInfo.realSwapchain, &refreshCycle);
            if (refreshResult == VK_SUCCESS && refreshCycle.refreshDuration > 0)
            {
                const double   detectedOutputHz   = 1000000000.0 / static_cast<double>(refreshCycle.refreshDuration);
                const uint32_t normalizedTargetHz = configuredTargetHz == 0 && detectedOutputHz >= 1.0 && detectedOutputHz <= maximumTargetOutputHz
                                                        ? normalizeDetectedOutputHz(detectedOutputHz)
                                                        : 0;
                if (configuredTargetHz == 0 && normalizedTargetHz != 0)
                    presentInfo.targetOutputHz = normalizedTargetHz;
                presentInfo.displayRefreshDurationNs   = refreshCycle.refreshDuration;
                presentInfo.displayVsyncAnchorNs       = 0;
                presentInfo.displayPresentId           = 1;
                presentInfo.displayLastActualPresentId = 0;
                presentInfo.displayLastActualPresentNs = 0;
                NGLayerLog(NGLayerLogLevel::Info,
                           "[FISwapchain] VK_GOOGLE_display_timing active: refreshNs=%llu (%.3f Hz), configuredTargetHz=%u, "
                           "targetHz=%u, targetSource=%s, pastTiming=%s",
                           static_cast<unsigned long long>(refreshCycle.refreshDuration),
                           detectedOutputHz,
                           configuredTargetHz,
                           presentInfo.targetOutputHz,
                           configuredTargetHz != 0 ? "configured" : normalizedTargetHz != 0 ? "google-normalized" : "source-period-fallback",
                           presentInfo.pfnGetPastPresentationTiming ? "available" : "unavailable");
            }
            else
            {
                NGLayerLog(NGLayerLogLevel::Warning,
                           "[FISwapchain] VK_GOOGLE_display_timing unavailable: vkGetRefreshCycleDurationGOOGLE result=%d refreshNs=%llu",
                           static_cast<int>(refreshResult),
                           static_cast<unsigned long long>(refreshCycle.refreshDuration));
            }
        }
        else
        {
            NGLayerLog(NGLayerLogLevel::Warning, "[FISwapchain] VK_GOOGLE_display_timing extension is unavailable");
        }
    }
#endif

    presentMode      = realSwapchainCreateInfo.swapchain.presentMode;
    tearingSupported = (presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR || presentMode == VK_PRESENT_MODE_FIFO_RELAXED_KHR);

    // get all the images of the swapchain
    presentInfo.realSwapchainImageCount = 0;
    res = FiVulkanWrapper().vkGetSwapchainImagesKHR(device, presentInfo.realSwapchain, &presentInfo.realSwapchainImageCount, nullptr);
    if (res != VK_SUCCESS || presentInfo.realSwapchainImageCount > FFX_FRAME_INTERPOLATION_SWAP_CHAIN_MAX_BUFFER_COUNT)
        return VK_ERROR_INITIALIZATION_FAILED;
    res = FiVulkanWrapper().vkGetSwapchainImagesKHR(device, presentInfo.realSwapchain, &presentInfo.realSwapchainImageCount, presentInfo.realSwapchainImages);
    EXIT_ON_VKRESULT_NOT_SUCCESS(res);

    for (uint32_t i = 0; i < presentInfo.realSwapchainImageCount; ++i)
    {
        debugNameSetter.setDebugName(presentInfo.realSwapchainImages[i],
                                     VK_OBJECT_TYPE_IMAGE,
                                     "AMD FSR Real swapchain image %d",
                                     i);  // it's fine if this fails
    }

    presentInfo.realSwapchainImageDescription.type     = FFX_RESOURCE_TYPE_TEXTURE2D;
    presentInfo.realSwapchainImageDescription.format   = ffxGetSurfaceFormatVK(pCreateInfo->imageFormat);
    presentInfo.realSwapchainImageDescription.width    = pCreateInfo->imageExtent.width;
    presentInfo.realSwapchainImageDescription.height   = pCreateInfo->imageExtent.height;
    presentInfo.realSwapchainImageDescription.depth    = 1;
    presentInfo.realSwapchainImageDescription.mipCount = 1;
    presentInfo.realSwapchainImageDescription.flags    = FFX_RESOURCE_FLAGS_NONE;
    presentInfo.realSwapchainImageDescription.usage    = static_cast<FfxResourceUsage>(FFX_RESOURCE_USAGE_RENDERTARGET | FFX_RESOURCE_USAGE_UAV);

    // create the semaphore for each image to wait on
    for (uint32_t i = 0; i < presentInfo.realSwapchainImageCount; ++i)
    {
        res = createSemaphoreFormat(presentInfo.frameRenderedSemaphores[i], "AMD swapchain image semaphore %d", i);
        EXIT_ON_VKRESULT_NOT_SUCCESS(res);
    }

    // create the fake backbuffer images
    FFX_ASSERT_MESSAGE(pCreateInfo->minImageCount <= FFX_FRAME_INTERPOLATION_SWAP_CHAIN_MAX_BUFFER_COUNT, "Too many backbuffer requested");
    gameBufferCount = pCreateInfo->minImageCount;

    VkImageCreateInfo info = {};
    info.sType             = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.pNext             = nullptr;
    info.flags             = 0;
    info.imageType         = VK_IMAGE_TYPE_2D;
    info.format            = pCreateInfo->imageFormat;
    info.extent.width      = pCreateInfo->imageExtent.width;
    info.extent.height     = pCreateInfo->imageExtent.height;
    info.extent.depth      = 1;
    info.mipLevels         = 1;
    info.arrayLayers       = 1;
    info.samples           = VK_SAMPLE_COUNT_1_BIT;
    info.tiling            = VK_IMAGE_TILING_OPTIMAL;
    info.usage             = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    info.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;  // queue family ownership transfer will be handled manually

    VkPhysicalDeviceMemoryProperties memProperties;
    FiVulkanWrapper().vkGetPhysicalDeviceMemoryProperties(presentInfo.physicalDevice, &memProperties);

    for (uint32_t i = 0; i < gameBufferCount; ++i)
    {
        res = createImage(replacementSwapBuffers[i],
                          info,
                          presentInfo.realSwapchainImageDescription.format,
                          "AMD FSR Replacement BackBuffer %d",
                          i,
                          memProperties,
                          pAllocator);
        EXIT_ON_VKRESULT_NOT_SUCCESS(res);
    }
    // No need to set the layout of the images as vulkan API states that a presentable image starts out at an undefined layout.

    for (uint32_t i = 0; i < FFX_COUNTOF(interpolationOutputs); ++i)
    {
        res = createImage(
            interpolationOutputs[i], info, presentInfo.realSwapchainImageDescription.format, "AMD FSR Interpolation Output %d", i, memProperties, pAllocator);
        EXIT_ON_VKRESULT_NOT_SUCCESS(res);
    }

    if (presentInfo.compositionMode == FGSwapchainCompositionMode::eComposeOnGameQueue)
    {
        // Both display and skipped-display submissions must be possible after composition releases ownership.
        for (auto& commands : presentInfo.copyPresentLists)
            if (!commands.verify(presentInfo.device, presentInfo.presentQueue.familyIndex))
                return VK_ERROR_INITIALIZATION_FAILED;
        res = createImage(
            presentInfo.compositionOutput, info, presentInfo.realSwapchainImageDescription.format, "AMD FSR Composition Output", memProperties, pAllocator);
        EXIT_ON_VKRESULT_NOT_SUCCESS(res);
    }

    GET_DEVICE_PROC_ADDR(vkSetHdrMetadataEXT);

    return res;
}

void FrameInterpolationSwapChainVK::cleanupCpuSyncResources()
{
#ifdef FFX_PLATFORM_WINDOWS
    if (criticalSectionsInitialized)
    {
        DeleteCriticalSection(&criticalSection);
        DeleteCriticalSection(&criticalSectionUpdateConfig);
        DeleteCriticalSection(&presentInfo.scheduledFrameCriticalSection);
        DeleteCriticalSection(&presentInfo.swapchainCriticalSection);
        criticalSectionsInitialized = false;
    }

    SafeCloseHandle(presentInfo.presentEvent);
    SafeCloseHandle(presentInfo.interpolationEvent);
    SafeCloseHandle(presentInfo.pacerEvent);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    if (posixSyncInitialized)
    {
        pthread_mutex_destroy(&criticalSection);
        pthread_mutex_destroy(&criticalSectionUpdateConfig);
        pthread_mutex_destroy(&presentInfo.swapchainMutex);
        pthread_mutex_destroy(&presentInfo.presentMutex);
        pthread_mutex_destroy(&presentInfo.interpolationMutex);
        pthread_mutex_destroy(&presentInfo.pacerMutex);
        pthread_cond_destroy(&presentInfo.presentCond);
        pthread_cond_destroy(&presentInfo.interpolationCond);
        pthread_cond_destroy(&presentInfo.pacerCond);
        posixSyncInitialized = false;
    }

    // reset display timing state for clean re-init on swapchain recreation
    presentInfo.pfnGetRefreshCycleDuration = nullptr;
    presentInfo.pfnGetPastPresentationTiming = nullptr;
    presentInfo.displayRefreshDurationNs = 0;
    presentInfo.displayVsyncAnchorNs = 0;
    presentInfo.displayPresentId = 1;
    presentInfo.displayLastActualPresentId = 0;
    presentInfo.displayLastActualPresentNs = 0;
    presentInfo.displayTimingEpochNs = 0;
    presentInfo.displayCumulativePhaseErrorNs = 0;
    presentInfo.displayExpectedIntervalNs.store(0, std::memory_order_relaxed);
    presentInfo.displayIdealPresentNs = 0;
    presentInfo.displayCpuPhaseAnchorNs = 0;
    presentInfo.displayLastExpectedPositionNs = 0;
    presentInfo.displayLastExpectedValid = false;
    presentInfo.displayExpectations = {};
    presentInfo.displayRefreshQueryFailed = false;
#endif
}

void FrameInterpolationSwapChainVK::destroySwapchain(VkDevice device, const VkAllocationCallbacks* pAllocator)
{
    (void)pAllocator;
    pAllocator = getAllocationCallbacks();

    if (presentInfo.device == VK_NULL_HANDLE)
    {
        if (device != VK_NULL_HANDLE && retiredSwapchain != VK_NULL_HANDLE)
        {
            if (FiVulkanWrapper().vkDeviceWaitIdle)
            {
                FiVulkanWrapper().vkDeviceWaitIdle(device);
            }
            if (FiVulkanWrapper().vkDestroySwapchainKHR)
            {
                FiVulkanWrapper().vkDestroySwapchainKHR(device, retiredSwapchain, pAllocator);
            }
            retiredSwapchain = VK_NULL_HANDLE;
        }
        killPresenterThread();
        cleanupCpuSyncResources();
        return;
    }

    FFX_ASSERT_MESSAGE(device == presentInfo.device, "Attempting to destroy Frame interpolation swapchain with another device");
    if (device == VK_NULL_HANDLE || device != presentInfo.device)
        return;

    // Bound the pre-shutdown semaphore wait so active workers can finish queued presents without
    // stalling resize indefinitely. Workers are stopped and joined before the definitive queue/device drain.
    //   drainFrames = clamp(outstandingFrames + 1, 2, 6)
    //   timeout = clamp(drainFrames * framePeriod * 3, 50 ms, 400 ms)
    constexpr uint64_t kDefaultFramePeriodNs = 16666667ull;  // 60 Hz fallback
    constexpr uint64_t kSafetyFactor         = 3ull;         // jitter/driver scheduling headroom
    constexpr uint64_t kMinDrainFrames       = 2ull;
    constexpr uint64_t kMaxDrainFrames       = 6ull;
    constexpr uint64_t kMinDestroyWaitNs     = 50ull * 1000ull * 1000ull;   // 50 ms
    constexpr uint64_t kMaxDestroyWaitNs     = 400ull * 1000ull * 1000ull;  // 400 ms

    uint64_t framePeriodNs = kDefaultFramePeriodNs;
#if FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    if (presentInfo.displayRefreshDurationNs > 0)
    {
        framePeriodNs = presentInfo.displayRefreshDurationNs;
    }
#endif

    const uint64_t lastPresentValue  = presentInfo.lastPresentSemaphoreValue.load(std::memory_order_acquire);
    uint64_t       outstandingFrames = 0;
    if (framesSentForPresentation > lastPresentValue)
    {
        outstandingFrames = framesSentForPresentation - lastPresentValue;
    }

    uint64_t drainFrames = outstandingFrames + 1;
    if (drainFrames < kMinDrainFrames)
        drainFrames = kMinDrainFrames;
    else if (drainFrames > kMaxDrainFrames)
        drainFrames = kMaxDrainFrames;

    uint64_t destroyWaitTimeoutNs = drainFrames * framePeriodNs * kSafetyFactor;
    if (destroyWaitTimeoutNs < kMinDestroyWaitNs)
        destroyWaitTimeoutNs = kMinDestroyWaitNs;
    else if (destroyWaitTimeoutNs > kMaxDestroyWaitNs)
        destroyWaitTimeoutNs = kMaxDestroyWaitNs;

    NGLayerLog(NGLayerLogLevel::Info,
               "[NGLayer][Resize] destroy wait budget: outstanding=%llu drainFrames=%llu framePeriodNs=%llu safety=%llu timeoutNs=%llu",
               static_cast<unsigned long long>(outstandingFrames),
               static_cast<unsigned long long>(drainFrames),
               static_cast<unsigned long long>(framePeriodNs),
               static_cast<unsigned long long>(kSafetyFactor),
               static_cast<unsigned long long>(destroyWaitTimeoutNs));

    if (!waitForPresentSemaphores(destroyWaitTimeoutNs))
    {
        NGLayerLog(NGLayerLogLevel::Warning, "[NGLayer][Resize] waitForPresents timeout during destroy; continuing teardown");
    }

    // Quiesce and join presenter workers before the definitive queue/device drain so no
    // late worker submission or presentation can race subsequent resource destruction.
    killPresenterThread();
    for (auto& registeredCommandList : registeredInterpolationCommandLists)
    {
        registeredCommandList = nullptr;
    }

    const VkResult idleResult = waitForQueuesAndDeviceIdle();
    for (auto& commands : presentInfo.copyPresentLists)
        if (commands.initiated())
        {
            if (idleResult == VK_SUCCESS)
                commands.releaseAfterDeviceIdle();
            else if (commands.releaseWhenIdle(device, 0) != VK_SUCCESS)
                commands.abandon();
        }
    presentInfo.commandPool.releaseAll(device, 0, idleResult == VK_SUCCESS);

    // Reset queue information and destroy host synchronization primitives now that workers have joined.
    presentInfo.gameQueue.reset();
    presentInfo.interpolationQueue.reset();
    presentInfo.asyncComputeQueue.reset();
    presentInfo.presentQueue.reset();
    imageAcquireQueue.reset();
    cleanupCpuSyncResources();

    auto destroySemaphore = [device, pAllocator](VkSemaphore& semaphore) {
        if (semaphore != VK_NULL_HANDLE)
        {
            FiVulkanWrapper().vkDestroySemaphore(device, semaphore, pAllocator);
            semaphore = VK_NULL_HANDLE;
        }
    };

    // destroy semaphores
    destroySemaphore(presentInfo.gameSemaphore);
    destroySemaphore(presentInfo.interpolationSemaphore);
    destroySemaphore(presentInfo.presentSemaphore);
    destroySemaphore(presentInfo.replacementBufferSemaphore);
    destroySemaphore(presentInfo.compositionSemaphore);

    for (uint32_t i = 0; i < FFX_FRAME_INTERPOLATION_SWAP_CHAIN_MAX_ACQUIRE_SEMAPHORE_COUNT; ++i)
    {
        destroySemaphore(presentInfo.acquireSemaphores[i]);
    }

    // Drop cached views before their native and SDK-owned images are destroyed.
    releaseUiBlitGpuResources(device, nullptr);

    // Destroy the real swapchain only when owned.
    if (presentInfo.realSwapchainOwned && presentInfo.realSwapchain != VK_NULL_HANDLE)
    {
        FiVulkanWrapper().vkDestroySwapchainKHR(device, presentInfo.realSwapchain, pAllocator);
    }
    presentInfo.realSwapchain = VK_NULL_HANDLE;

    if (retiredSwapchain != VK_NULL_HANDLE)
    {
        FiVulkanWrapper().vkDestroySwapchainKHR(device, retiredSwapchain, pAllocator);
        retiredSwapchain = VK_NULL_HANDLE;
    }

    // destroy semaphores of each image
    for (uint32_t i = 0; i < FFX_FRAME_INTERPOLATION_SWAP_CHAIN_MAX_BUFFER_COUNT; ++i)
    {
        presentInfo.realSwapchainImages[i] = VK_NULL_HANDLE;
        destroySemaphore(presentInfo.frameRenderedSemaphores[i]);
    }

    // destroy replacement buffers & interpolation outputs
    for (uint32_t i = 0; i < FFX_FRAME_INTERPOLATION_SWAP_CHAIN_MAX_BUFFER_COUNT; ++i)
    {
        destroyImage(replacementSwapBuffers[i], pAllocator);
    }

    for (uint32_t i = 0; i < FFX_COUNTOF(interpolationOutputs); ++i)
    {
        destroyImage(interpolationOutputs[i], pAllocator);
    }

    destroyImage(presentInfo.compositionOutput, pAllocator);

    destroyImage(uiReplacementBuffer, pAllocator);
    directOutputPending             = false;
    lastLoggedFrameGenerationSource = FrameGenerationSource::Unknown;
    presentInfo.device              = VK_NULL_HANDLE;
}

VkResult FrameInterpolationSwapChainVK::getSwapchainImages(VkDevice device, uint32_t* pSwapchainImageCount, VkImage* pSwapchainImages)
{
    FFX_ASSERT_MESSAGE(device == presentInfo.device, "Attempting to get frame interpolation swapchain images with another device");

    if (pSwapchainImages == nullptr)
    {
        *pSwapchainImageCount = gameBufferCount;
        return VK_SUCCESS;
    }

    const uint32_t requestedCount = *pSwapchainImageCount;
    const uint32_t copyCount      = (requestedCount < gameBufferCount) ? requestedCount : gameBufferCount;
    for (uint32_t i = 0; i < copyCount; ++i)
    {
        pSwapchainImages[i] = replacementSwapBuffers[i].image;
    }
    *pSwapchainImageCount = copyCount;
    return (requestedCount < gameBufferCount) ? VK_INCOMPLETE : VK_SUCCESS;
}

void FrameInterpolationSwapChainVK::discardOutstandingInterpolationCommandLists()
{
    // drop any outstanding interpolaton command lists
    for (int i = 0; i < FFX_COUNTOF(registeredInterpolationCommandLists); i++)
    {
        if (registeredInterpolationCommandLists[i] != nullptr)
        {
            registeredInterpolationCommandLists[i]->drop();
            registeredInterpolationCommandLists[i] = nullptr;
        }
    }
}

void FrameInterpolationSwapChainVK::setFrameGenerationConfig(FfxFrameGenerationConfig const* config)
{
    FFX_ASSERT(config);
#ifdef FFX_PLATFORM_WINDOWS
    EnterCriticalSection(&criticalSectionUpdateConfig);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_lock(&criticalSectionUpdateConfig);
#endif

    // if config is a pointer to the internal config ::present called this function to apply the changes
    bool applyChangesNow = (config == &nextFrameGenerationConfig);

    FfxPresentCallbackFunc inputPresentCallback    = (nullptr != config->presentCallback) ? config->presentCallback : ffxFrameInterpolationUiComposition;
    void*                  inputPresentCallbackCtx = (nullptr != config->presentCallback) ? config->presentCallbackContext : nullptr;
    VulkanQueue            inputInterpolationQueue = config->allowAsyncWorkloads ? presentInfo.asyncComputeQueue : presentInfo.gameQueue;

    // if this is called externally just copy the new config to the internal copy to avoid potentially stalling on criticalSection
    if (!applyChangesNow)
    {
        nextFrameGenerationConfig = *config;

        if (presentInfo.compositionMode == FGSwapchainCompositionMode::eComposeOnGameQueue)
        {
            // since we compose on gameQueue anyway we should run interpolation on it too, to avoid semaphores
            nextFrameGenerationConfig.allowAsyncWorkloads = false;
            inputInterpolationQueue                       = presentInfo.gameQueue;
        }

        // in case of actual reconfiguration: apply the changes immediately
        if (presentInfo.interpolationQueue.queue != inputInterpolationQueue.queue || interpolationEnabled != config->frameGenerationEnabled ||
            presentCallback != inputPresentCallback || presentCallbackContext != inputPresentCallbackCtx ||
            frameGenerationCallback != config->frameGenerationCallback || frameGenerationCallbackContext != config->frameGenerationCallbackContext ||
            presentInterpolatedOnly != config->onlyPresentInterpolated || drawDebugPacingLines != config->drawDebugPacingLines)
        {
            applyChangesNow = true;
        }
    }

    if (applyChangesNow)
    {
#ifdef FFX_PLATFORM_WINDOWS
        EnterCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
        pthread_mutex_lock(&criticalSection);
#endif

        currentFrameID          = config->frameID;
        presentInterpolatedOnly = config->onlyPresentInterpolated;
        drawDebugPacingLines    = config->drawDebugPacingLines;

        if (presentInfo.interpolationQueue.queue != inputInterpolationQueue.queue)
        {
            waitForPresents();
            discardOutstandingInterpolationCommandLists();

            // change interpolation queue
            presentInfo.interpolationQueue = inputInterpolationQueue;
        }

        if (interpolationEnabled != config->frameGenerationEnabled || presentCallback != inputPresentCallback ||
            presentCallbackContext != inputPresentCallbackCtx || frameGenerationCallback != config->frameGenerationCallback ||
            frameGenerationCallbackContext != config->frameGenerationCallbackContext)
        {
            waitForPresents();
            presentCallback                = inputPresentCallback;
            presentCallbackContext         = inputPresentCallbackCtx;
            frameGenerationCallback        = config->frameGenerationCallback;
            frameGenerationCallbackContext = config->frameGenerationCallbackContext;

            // handle interpolation mode change
            if (interpolationEnabled != config->frameGenerationEnabled)
            {
                interpolationEnabled            = config->frameGenerationEnabled;
                directOutputPending             = false;
                lastLoggedFrameGenerationSource = FrameGenerationSource::Unknown;
                NGLayerLog(NGLayerLogLevel::Info, "[FISwapchain] Frame generation %s", interpolationEnabled ? "enabled" : "disabled");
                if (interpolationEnabled)
                {
                    frameInterpolationResetCondition = true;
                    pacingResetCondition             = true;

                    spawnPresenterThread();
                }
                else
                {
                    pacingResetCondition = false;
                    killPresenterThread();
                    waitForQueuesAndDeviceIdle();
                }
            }
        }
#ifdef FFX_PLATFORM_WINDOWS
        LeaveCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
        pthread_mutex_unlock(&criticalSection);
#endif
    }
#ifdef FFX_PLATFORM_WINDOWS
    LeaveCriticalSection(&criticalSectionUpdateConfig);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_unlock(&criticalSectionUpdateConfig);
#endif
}

bool FrameInterpolationSwapChainVK::waitForPresentSemaphores(uint64_t timeoutNs)
{
    if (waitForCopySubmit(presentInfo, UINT64_MAX, timeoutNs) != VK_SUCCESS)
        return false;
    bool waitRes = waitForSemaphoreValue(presentInfo.device, presentInfo.gameSemaphore, gameSemaphoreValue, timeoutNs, presentInfo.waitCallback);
    waitRes &= waitForSemaphoreValue(presentInfo.device, presentInfo.interpolationSemaphore, interpolationSemaphoreValue, timeoutNs, presentInfo.waitCallback);

    if (framesSentForPresentation > 0)
    {
        waitRes &= waitForSemaphoreValue(presentInfo.device, presentInfo.presentSemaphore, framesSentForPresentation, timeoutNs, presentInfo.waitCallback);
    }
    if (!waitRes)
    {
        NGLayerLog(NGLayerLogLevel::Warning,
                   "[NGLayer][Resize] waitForPresents semaphore wait timed out: game=%llu interp=%llu present=%llu sent=%llu timeoutNs=%llu",
                   static_cast<unsigned long long>(gameSemaphoreValue),
                   static_cast<unsigned long long>(interpolationSemaphoreValue),
                   static_cast<unsigned long long>(presentInfo.lastPresentSemaphoreValue),
                   static_cast<unsigned long long>(framesSentForPresentation),
                   static_cast<unsigned long long>(timeoutNs));
    }
    return waitRes;
}

VkResult FrameInterpolationSwapChainVK::waitForQueuesAndDeviceIdle()
{
    if (presentInfo.device == VK_NULL_HANDLE)
        return VK_SUCCESS;

    // Queue/device idle requires the same external synchronization as submit.
    // Lock each distinct queue once: the FI roles frequently alias each other.
    VkQueue queues[] = {
        presentInfo.asyncComputeQueue.queue,
        presentInfo.interpolationQueue.queue,
        presentInfo.presentQueue.queue,
        presentInfo.gameQueue.queue,
        imageAcquireQueue.queue,
    };
    std::sort(std::begin(queues), std::end(queues), std::less<VkQueue>());
    const auto queuesEnd = std::unique(std::begin(queues), std::end(queues));

    bool hasActiveQueue = false;
    for (auto queue = std::begin(queues); queue != queuesEnd; ++queue)
    {
        if (*queue != VK_NULL_HANDLE)
        {
            hasActiveQueue = true;
            break;
        }
    }

    const auto& functions = FiVulkanWrapper();
    if ((hasActiveQueue && !functions.vkQueueWaitIdle) || !functions.vkDeviceWaitIdle)
        return VK_ERROR_INITIALIZATION_FAILED;

    std::mutex* mutexes[FFX_COUNTOF(queues)]{};
    size_t      mutexCount = 0;
    for (auto queue = std::begin(queues); queue != queuesEnd; ++queue)
    {
        if (*queue != VK_NULL_HANDLE)
            mutexes[mutexCount++] = &GetVkQueueSubmissionMutex(*queue, presentInfo.device);
    }
    std::sort(mutexes, mutexes + mutexCount, std::less<std::mutex*>{});
    const auto                   mutexesEnd = std::unique(mutexes, mutexes + mutexCount);
    std::unique_lock<std::mutex> queueLocks[FFX_COUNTOF(queues)];
    for (auto* mtx = mutexes; mtx != mutexesEnd; ++mtx)
    {
        queueLocks[mtx - mutexes] = std::unique_lock<std::mutex>(**mtx);
    }

    for (auto queue = std::begin(queues); queue != queuesEnd; ++queue)
    {
        if (*queue != VK_NULL_HANDLE)
        {
            const VkResult res = functions.vkQueueWaitIdle(*queue);
            if (res != VK_SUCCESS)
                return res;
        }
    }

    return functions.vkDeviceWaitIdle(presentInfo.device);
}

bool FrameInterpolationSwapChainVK::waitForPresents(uint64_t timeoutNs)
{
    if (!waitForPresentSemaphores(timeoutNs))
        return false;

    return waitForQueuesAndDeviceIdle() == VK_SUCCESS;
}

FfxResource FrameInterpolationSwapChainVK::interpolationOutput(int index)
{
    index = interpolationBufferIndex;

    FfxResourceDescription interpolateDesc = interpolationOutputs[index].description;
    return ffxGetResourceVK(interpolationOutputs[index].image, interpolateDesc, nullptr, FFX_RESOURCE_STATE_GENERIC_UAV);
}

FfxErrorCode FrameInterpolationSwapChainVK::getDirectInterpolationOutput(uint32_t expectedWidth, uint32_t expectedHeight, FfxResource* output)
{
#ifdef FFX_PLATFORM_WINDOWS
    EnterCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_lock(&criticalSection);
#endif

    FfxErrorCode result = FFX_ERROR_INVALID_ARGUMENT;
    directOutputPending = false;
    if (expectedWidth && expectedHeight && interpolationEnabled && presentInfo.interpolationQueue.queue == presentInfo.gameQueue.queue &&
        presentInfo.presentQueue.familyIndex == presentInfo.gameQueue.familyIndex)
    {
        const VkSemaphore availabilitySemaphore =
            presentInfo.compositionMode == FGSwapchainCompositionMode::eComposeOnPresentQueue ? presentInfo.compositionSemaphore : presentInfo.presentSemaphore;
        const uint64_t requiredValue  = interpolationOutputs[interpolationBufferIndex].availabilitySemaphoreValue;
        uint64_t       completedValue = 0;
        const VkResult queryResult    = FiVulkanWrapper().vkGetSemaphoreCounterValue(presentInfo.device, availabilitySemaphore, &completedValue);
        if (queryResult != VK_SUCCESS)
        {
            NGLayerLog(NGLayerLogLevel::Error, "[NGLayerVerify][AvailabilityV2] QueryFailed: slot=%u result=%d", interpolationBufferIndex, queryResult);
            result = FFX_ERROR_BACKEND_API_ERROR;
        }
        else if (completedValue < requiredValue)
        {
            result = FFX_ERROR_RESOURCE_BUSY;
        }
        else if (interpolationOutputs[interpolationBufferIndex].description.width != expectedWidth ||
                 interpolationOutputs[interpolationBufferIndex].description.height != expectedHeight)
        {
            NGLayerLog(NGLayerLogLevel::Info,
                       "[NGLayerVerify][DirectOutput] SDKDirectOutputSizeMismatch: slot=%u expected=%ux%u actual=%ux%u",
                       interpolationBufferIndex,
                       expectedWidth,
                       expectedHeight,
                       interpolationOutputs[interpolationBufferIndex].description.width,
                       interpolationOutputs[interpolationBufferIndex].description.height);
        }
        else
        {
            directOutputBufferIndex = interpolationBufferIndex;
            *output                 = interpolationOutput();
            // Availability was checked before handing the image to an external producer.
            // Import it with a discard transition rather than assuming its previous layout.
            output->description.flags = static_cast<FfxResourceFlags>(output->description.flags | FFX_RESOURCE_FLAGS_UNDEFINED);
            directOutputPending       = true;
            result                    = FFX_OK;
        }
    }
    else
    {
        NGLayerLog(NGLayerLogLevel::Warning,
                   "[NGLayerVerify][DirectOutput] SDKDirectOutputUnavailable: enabled=%d gameQueue=%p interpolationQueue=%p gameFamily=%u presentFamily=%u",
                   interpolationEnabled ? 1 : 0,
                   static_cast<const void*>(presentInfo.gameQueue.queue),
                   static_cast<const void*>(presentInfo.interpolationQueue.queue),
                   presentInfo.gameQueue.familyIndex,
                   presentInfo.presentQueue.familyIndex);
    }

#ifdef FFX_PLATFORM_WINDOWS
    LeaveCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_unlock(&criticalSection);
#endif

    return result;
}

void FrameInterpolationSwapChainVK::logFrameGenerationSource(FrameGenerationSource source)
{
    if (source == lastLoggedFrameGenerationSource)
    {
        return;
    }

    const char* name = "unknown";
    switch (source)
    {
    case FrameGenerationSource::Unknown:
        break;
    case FrameGenerationSource::NfruInterpolation:
        name = "nfru-interp";
        break;
    }
    lastLoggedFrameGenerationSource = source;
    NGLayerLog(NGLayerLogLevel::Info, "FrameGenerationDispatch: src=%s frame=%llu fi=%p", name, static_cast<unsigned long long>(currentFrameID), this);
}

VkResult FrameInterpolationSwapChainVK::dispatchInterpolationCommands(
    uint32_t currentBackBufferIndex, FfxResource* pInterpolatedFrame, FfxResource* pRealFrame, SubmissionSemaphores& semaphoresToWait, bool directOutput)
{
    const ImageState ReplacementBufferTransferState = getReplacementBufferTransferState(presentInfo);
    FFX_ASSERT(pInterpolatedFrame);
    FFX_ASSERT(pRealFrame);

    VkImage                currentBackBuffer = replacementSwapBuffers[currentBackBufferIndex].image;
    FfxResourceDescription gameFrameDesc     = replacementSwapBuffers[currentBackBufferIndex].description;
    FfxResource            backbuffer        = ffxGetResourceVK(currentBackBuffer, gameFrameDesc, nullptr, presentInfo.replacementBufferState);

    *pRealFrame = backbuffer;

    if (directOutput)
    {
        // TODO: Add completion and queue-family ownership transfer for
        // direct output when interpolationQueue differs from gameQueue.
        // The application's command list has already dispatched into this output.
        // Its present wait semaphore is forwarded through gameSemaphore, then this
        // submission makes the normal interpolation/present path wait for it.
        SubmissionSemaphores semaphoresToSignal;
        semaphoresToSignal.add(presentInfo.interpolationSemaphore, interpolationSemaphoreValue + 1);
        VkResult res = presentInfo.interpolationQueue.submit(VK_NULL_HANDLE, semaphoresToWait, semaphoresToSignal);
        if (res != VK_SUCCESS)
            return res;
        ++interpolationSemaphoreValue;
        logFrameGenerationSource(FrameGenerationSource::NfruInterpolation);

        *pInterpolatedFrame              = interpolationOutput();
        frameInterpolationResetCondition = false;
        return VK_SUCCESS;
    }

    // interpolation queue must wait for output resource to become available
    if (presentInfo.compositionMode == FGSwapchainCompositionMode::eComposeOnPresentQueue)
    {
        // in those cases, interpolation output is available after composition
        semaphoresToWait.add(presentInfo.compositionSemaphore, interpolationOutputs[interpolationBufferIndex].availabilitySemaphoreValue);
    }
    else if (presentInfo.compositionMode == FGSwapchainCompositionMode::eComposeOnGameQueue)
    {
        // when there is a copy on the present queue from the present thread, the interpolation output will be available when the present semaphore is signaled
        semaphoresToWait.add(presentInfo.presentSemaphore, interpolationOutputs[interpolationBufferIndex].availabilitySemaphoreValue);
    }

    // check necessary transitions
    ImageBarrierHelper reacquireInterpolationBarriers;
    ImageBarrierHelper preInterpolationBarriers;
    ImageBarrierHelper acquireBackbufferBarriers;
    if (presentInfo.gameQueue.familyIndex != presentInfo.interpolationQueue.familyIndex)
    {
        acquireBackbufferBarriers.add(currentBackBuffer,
                                      ReplacementBufferTransferState.accessMask,
                                      ReplacementBufferTransferState.accessMask,
                                      ReplacementBufferTransferState.layout,
                                      ReplacementBufferTransferState.layout,
                                      presentInfo.gameQueue.familyIndex,
                                      presentInfo.interpolationQueue.familyIndex);
        preInterpolationBarriers.add(acquireBackbufferBarriers.barriers[0]);
    }

    const bool needReacquireInterpolationOutput = interpolationOutputs[interpolationBufferIndex].ownedByPresentQueue;
    if (needReacquireInterpolationOutput)
    {
        reacquireInterpolationBarriers.add(interpolationOutputs[interpolationBufferIndex].image,
                                           0,
                                           0,
                                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                           presentInfo.presentQueue.familyIndex,
                                           presentInfo.interpolationQueue.familyIndex);
        preInterpolationBarriers.add(
            interpolationOutputs[interpolationBufferIndex].image, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    }
    else
    {
        // interpolation texture previous content doesn't matter here so we can use an undefined source layout
        preInterpolationBarriers.add(
            interpolationOutputs[interpolationBufferIndex].image, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    }

    auto pRegisteredCommandList = registeredInterpolationCommandLists[currentBackBufferIndex];
    if (pRegisteredCommandList != nullptr)
    {
        SubmissionSemaphores semaphoresToSignal;

        if (reacquireInterpolationBarriers.count > 0 || preInterpolationBarriers.count > 0)
        {
            // we have some necessary transitions, but we need a new command list

            VkCommands* interpolationCommandList = presentInfo.commandPool.get(presentInfo.device, presentInfo.interpolationQueue, "interpolationCommandList");
            if (interpolationCommandList != nullptr)
            {
                VkCommandBuffer interpolationCommandBuffer = interpolationCommandList->reset();

                reacquireInterpolationBarriers.record(interpolationCommandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                preInterpolationBarriers.record(interpolationCommandBuffer);
                // there is nothing to signal
                VkResult res = interpolationCommandList->execute(semaphoresToWait, semaphoresToSignal);
                if (res != VK_SUCCESS)
                    return res;
                if (needReacquireInterpolationOutput)
                    interpolationOutputs[interpolationBufferIndex].ownedByPresentQueue = false;
            }
            else
                return VK_ERROR_OUT_OF_POOL_MEMORY;
        }

        semaphoresToSignal.add(presentInfo.interpolationSemaphore, interpolationSemaphoreValue + 1);

        VkResult res = pRegisteredCommandList->execute(semaphoresToWait, semaphoresToSignal);
        if (res != VK_SUCCESS)
            return res;
        ++interpolationSemaphoreValue;

        frameInterpolationResetCondition = false;
        *pInterpolatedFrame              = interpolationOutput();
    }
    else
    {
        VkCommands* interpolationCommandList = presentInfo.commandPool.get(presentInfo.device, presentInfo.interpolationQueue, "interpolationCommandList");
        if (interpolationCommandList == nullptr)
        {
            return VK_ERROR_OUT_OF_POOL_MEMORY;
        }
        VkCommandBuffer interpolationCommandBuffer = interpolationCommandList->reset();

        FfxResource interpolatedResource = interpolationOutput();
        VkImage     interpolatedImage    = static_cast<VkImage>(interpolatedResource.resource);

        FFX_ASSERT_MESSAGE(interpolationOutputs[interpolationBufferIndex].image == interpolatedImage, "Error when querying interpolation output");

        FfxFrameGenerationDispatchDescription desc{};
        desc.commandList           = ffxGetCommandListVK(interpolationCommandBuffer);
        desc.outputs[0]            = interpolatedResource;
        desc.presentColor          = backbuffer;
        desc.reset                 = frameInterpolationResetCondition;
        desc.numInterpolatedFrames = 1;
        desc.frameID               = currentFrameID;

        // execute the necessary transitions
        reacquireInterpolationBarriers.record(interpolationCommandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        preInterpolationBarriers.record(interpolationCommandBuffer);

        uint32_t compositionQueueFamily = VK_QUEUE_FAMILY_IGNORED;
        if (presentInfo.compositionMode == FGSwapchainCompositionMode::eComposeOnPresentQueue)
        {
            compositionQueueFamily = presentInfo.presentQueue.familyIndex;
        }
        else if (presentInfo.compositionMode == FGSwapchainCompositionMode::eComposeOnGameQueue)
        {
            compositionQueueFamily = presentInfo.gameQueue.familyIndex;
        }
        const bool needReleaseToComposition =
            (compositionQueueFamily != VK_QUEUE_FAMILY_IGNORED) && (presentInfo.interpolationQueue.familyIndex != compositionQueueFamily);

        ImageBarrierHelper releaseBackbufferBarriers;
        if (needReleaseToComposition && !presentInterpolatedOnly)
        {
            releaseBackbufferBarriers.add(currentBackBuffer,
                                          ReplacementBufferTransferState.accessMask,
                                          ReplacementBufferTransferState.accessMask,
                                          ReplacementBufferTransferState.layout,
                                          ReplacementBufferTransferState.layout,
                                          presentInfo.interpolationQueue.familyIndex,
                                          compositionQueueFamily);
        }

        const bool           callbackSucceeded = (frameGenerationCallback(&desc, frameGenerationCallbackContext) == FFX_OK);
        SubmissionSemaphores semaphoresToSignal;
        semaphoresToSignal.add(presentInfo.interpolationSemaphore, interpolationSemaphoreValue + 1);
        if (callbackSucceeded)
        {
            ImageBarrierHelper postInterpolationBarriers;
            if (needReleaseToComposition)
            {
                // interpolation output queue family ownership transfer
                postInterpolationBarriers.add(interpolatedImage,
                                              InterpolationBufferTransferState.accessMask,
                                              InterpolationBufferTransferState.accessMask,
                                              InterpolationBufferTransferState.layout,
                                              InterpolationBufferTransferState.layout,
                                              presentInfo.interpolationQueue.familyIndex,
                                              compositionQueueFamily);

                if (releaseBackbufferBarriers.count > 0)
                    postInterpolationBarriers.add(releaseBackbufferBarriers.barriers[0]);
                postInterpolationBarriers.record(interpolationCommandBuffer);
            }

            VkResult res = interpolationCommandList->execute(semaphoresToWait, semaphoresToSignal);
            if (res != VK_SUCCESS)
                return res;
            ++interpolationSemaphoreValue;
            if (needReacquireInterpolationOutput)
                interpolationOutputs[interpolationBufferIndex].ownedByPresentQueue = false;
        }
        else
        {
            if (acquireBackbufferBarriers.count > 0 || releaseBackbufferBarriers.count > 0)
            {
                interpolationCommandBuffer = interpolationCommandList->reset();
                acquireBackbufferBarriers.record(interpolationCommandBuffer);
                releaseBackbufferBarriers.record(interpolationCommandBuffer);
                VkResult res = interpolationCommandList->execute(semaphoresToWait, semaphoresToSignal);
                if (res != VK_SUCCESS)
                    return res;
            }
            else
            {
                VkResult res = interpolationCommandList->drop();
                if (res != VK_SUCCESS)
                    return res;
                res = presentInfo.interpolationQueue.submit(VK_NULL_HANDLE, semaphoresToWait, semaphoresToSignal);
                if (res != VK_SUCCESS)
                    return res;
            }
            ++interpolationSemaphoreValue;
        }

        // reset condition if at least one frame was interpolated
        *pInterpolatedFrame = interpolationOutput();
        if (!callbackSucceeded || (frameInterpolationResetCondition && !externalGeneratedOutput))
        {
            pInterpolatedFrame->resource = nullptr;
        }
        frameInterpolationResetCondition = !callbackSucceeded;
    }
    return VK_SUCCESS;
}

VkImageMemoryBarrier FrameinterpolationPresentInfo::queueFamilyOwnershipTransferGameToPresent(const FfxResource& resource) const
{
    VkAccessFlags accessMask  = getVKAccessFlagsFromResourceState2(resource.state);
    VkImageLayout imageLayout = getVKImageLayoutFromResourceState2(resource.state);
    return getImageMemoryBarrier(
        static_cast<VkImage>(resource.resource), accessMask, accessMask, imageLayout, imageLayout, gameQueue.familyIndex, presentQueue.familyIndex);
}

VkResult FrameInterpolationSwapChainVK::presentInterpolated(
    const VkPresentInfoKHR* pPresentInfo, uint32_t currentBackBufferIndex, bool needUICopy, bool directOutput, uint64_t chainedWaitValue)
{
    const ImageState     ReplacementBufferTransferState = getReplacementBufferTransferState(presentInfo);
    SubmissionSemaphores ToWaitGameQueue;

    SubmissionSemaphores toSignalGameQueue;
    toSignalGameQueue.add(presentInfo.gameSemaphore, gameSemaphoreValue + 1);

    // wait on the provided semaphores on the game queue
    addPresentInfoSemaphores(
        pPresentInfo, ToWaitGameQueue, presentInfo.gameSemaphore, chainedWaitValue);  // we need to wait on the semaphores the user provided

    // transfer the replacement buffer from game queue to interpolation queue
    const bool replacementBufferNeedsOwnershipTransfer = (presentInfo.gameQueue.familyIndex != presentInfo.interpolationQueue.familyIndex);
    bool       uiSurfaceNeedsOwnershipTransfer         = false;
    if (presentInfo.compositionMode == FGSwapchainCompositionMode::eComposeOnPresentQueue)
    {
        uiSurfaceNeedsOwnershipTransfer =
            (presentInfo.gameQueue.familyIndex != presentInfo.presentQueue.familyIndex) && (presentInfo.currentUiSurface.resource != VK_NULL_HANDLE);
    }

    bool uiCopySubmitted = false;
    if (replacementBufferNeedsOwnershipTransfer || uiSurfaceNeedsOwnershipTransfer || needUICopy)
    {
        VkCommands* ownershipTransferCommandList = presentInfo.commandPool.get(presentInfo.device, presentInfo.gameQueue, "ownershipTranferCommandList");
        if (ownershipTransferCommandList == nullptr)
        {
            return finishCopySubmit(&presentInfo, framesSentForPresentation, VK_ERROR_OUT_OF_POOL_MEMORY);
        }
        else
        {
            VkCommandBuffer ownershipCommandBuffer = ownershipTransferCommandList->reset();

            ImageBarrierHelper imageBarriers;
            if (replacementBufferNeedsOwnershipTransfer)
            {
                // transfer the fake backbuffer from game queue to interpolation queue
                imageBarriers.add(replacementSwapBuffers[currentBackBufferIndex].image,
                                  ReplacementBufferTransferState.accessMask,
                                  ReplacementBufferTransferState.accessMask,
                                  ReplacementBufferTransferState.layout,
                                  ReplacementBufferTransferState.layout,
                                  presentInfo.gameQueue.familyIndex,
                                  presentInfo.interpolationQueue.familyIndex);
            }
            bool uiCopied = false;
            if (needUICopy)
            {
                // copy the UI texture and transfer the internal resource to the present queue
                uiCopied = copyUiResource(ownershipCommandBuffer, uiSurfaceNeedsOwnershipTransfer);
            }
            else if (uiSurfaceNeedsOwnershipTransfer)
            {
                // transfer the UI texture from game queue to present queue
                imageBarriers.add(presentInfo.queueFamilyOwnershipTransferGameToPresent(presentInfo.currentUiSurface));
            }

            imageBarriers.record(ownershipCommandBuffer);

            VkResult res = ownershipTransferCommandList->execute(ToWaitGameQueue, toSignalGameQueue);
            if (res != VK_SUCCESS)
                return finishCopySubmit(&presentInfo, framesSentForPresentation, res);
            uiCopySubmitted = uiCopied;
        }
    }
    else
    {
        // add a signal on the game queue for the interpolation queue to wait on
        VkResult res = presentInfo.gameQueue.submit(VK_NULL_HANDLE, ToWaitGameQueue, toSignalGameQueue);
        if (res != VK_SUCCESS)
            return finishCopySubmit(&presentInfo, framesSentForPresentation, res);
    }
    ++gameSemaphoreValue;

    // interpolation should wait for the game semaphore
    SubmissionSemaphores ToWaitInterpolationQueue;
    ToWaitInterpolationQueue.add(presentInfo.gameSemaphore, gameSemaphoreValue);

    FfxResource interpolatedFrame{}, realFrame{};
#if FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    const uint64_t enqueuedNs = getPerformanceCountNow();
#endif
    const VkResult dispatched = dispatchInterpolationCommands(currentBackBufferIndex, &interpolatedFrame, &realFrame, ToWaitInterpolationQueue, directOutput);
    if (dispatched != VK_SUCCESS)
        return finishCopySubmit(&presentInfo, framesSentForPresentation, dispatched);
#ifdef FFX_PLATFORM_WINDOWS
    EnterCriticalSection(&presentInfo.scheduledFrameCriticalSection);
#endif

    PacingData entry{};
#if FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    const bool resetTimer = pacingResetCondition;
    pacingResetCondition  = false;
    entry.enqueuedNs      = enqueuedNs;
    entry.sourcePeriodNs  = previousSourceNs && !resetTimer ? enqueuedNs - previousSourceNs : 0;
    previousSourceNs      = enqueuedNs;
    entry.resetTimer      = resetTimer;
#endif
    entry.presentCallback        = presentCallback;
    entry.presentCallbackContext = presentCallbackContext;
    entry.drawDebugPacingLines   = drawDebugPacingLines;
    if (presentInfo.uiCompositionFlags & FFX_UI_COMPOSITION_FLAG_ENABLE_INTERNAL_UI_DOUBLE_BUFFERING)
    {
        entry.uiSurface = uiCopySubmitted
                              ? ffxGetResourceVK(uiReplacementBuffer.image, uiReplacementBuffer.description, nullptr, FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ)
                              : FfxResource{};
    }
    else
    {
        entry.uiSurface = presentInfo.currentUiSurface;
    }
    entry.presentMode                      = presentMode;
    entry.numFramesSentForPresentationBase = framesSentForPresentation;
    entry.gameSemaphoreValue               = gameSemaphoreValue;
    entry.usePremulAlphaComposite          = (presentInfo.uiCompositionFlags & FFX_UI_COMPOSITION_FLAG_USE_PREMUL_ALPHA) != 0;
    entry.realFrameHasUi                   = (presentInfo.uiCompositionFlags & FFX_UI_COMPOSITION_FLAG_REAL_FRAME_HAS_UI) != 0;
    entry.currentFrameID                   = currentFrameID;

    // interpolated
    PacingData::FrameInfo& fiInterpolated = entry.frames[PacingData::FrameType::Interpolated_1];
    if (interpolatedFrame.resource != nullptr)
    {
        fiInterpolated.doPresent                            = true;
        fiInterpolated.resource                             = interpolatedFrame;
        fiInterpolated.interpolationCompletedSemaphoreValue = interpolationSemaphoreValue;
        fiInterpolated.presentIndex                         = ++framesSentForPresentation;
    }

    // real
    if (!presentInterpolatedOnly)
    {
        PacingData::FrameInfo& fiReal = entry.frames[PacingData::FrameType::Real];
        if (realFrame.resource != nullptr)
        {
            fiReal.doPresent                            = true;
            fiReal.resource                             = realFrame;
            fiReal.interpolationCompletedSemaphoreValue = interpolationSemaphoreValue;
            fiReal.presentIndex                         = ++framesSentForPresentation;
        }
    }

    entry.replacementBufferSemaphoreSignal = framesSentForPresentation;
    entry.numFramesToPresent               = static_cast<uint32_t>(framesSentForPresentation - entry.numFramesSentForPresentationBase);

    if (fiInterpolated.doPresent)
    {
        interpolationOutputs[interpolationBufferIndex].availabilitySemaphoreValue = entry.numFramesSentForPresentationBase + 1;
        interpolationOutputs[interpolationBufferIndex].ownedByPresentQueue =
            (presentInfo.compositionMode == FGSwapchainCompositionMode::eComposeOnGameQueue &&
             presentInfo.interpolationQueue.familyIndex != presentInfo.presentQueue.familyIndex);
    }
    replacementSwapBuffers[currentBackBufferIndex].ownedByPresentQueue =
        (presentInfo.compositionMode == FGSwapchainCompositionMode::eComposeOnGameQueue &&
         presentInfo.gameQueue.familyIndex != presentInfo.presentQueue.familyIndex && entry.frames[PacingData::FrameType::Real].doPresent);

    if (uiCopySubmitted)
    {
        uint64_t uiReaderValue = framesSentForPresentation;
#if FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
        if (needUICopy && presentInfo.compositionMode == FGSwapchainCompositionMode::eComposeOnPresentQueue &&
            presentInfo.gameQueue.familyIndex == presentInfo.presentQueue.familyIndex && entry.realFrameHasUi && fiInterpolated.doPresent &&
            entry.frames[PacingData::FrameType::Real].doPresent && presentCallback == ffxFrameInterpolationUiComposition)
        {
            uiReaderValue = fiInterpolated.presentIndex;
        }
#endif
        uiReplacementBuffer.availabilitySemaphoreValue = uiReaderValue;
    }

    if (presentInfo.compositionMode == FGSwapchainCompositionMode::eComposeOnGameQueue && entry.numFramesToPresent > 0)
    {
        // launch composition now that PacingData has been set
        const VkResult submitted = submitCompositionOnGameQueue(entry);
        if (submitted != VK_SUCCESS)
        {
#ifdef FFX_PLATFORM_WINDOWS
            LeaveCriticalSection(&presentInfo.scheduledFrameCriticalSection);
#endif
            return finishCopySubmit(&presentInfo, framesSentForPresentation, submitted);
        }
        presentInfo.copyScheduled.store(framesSentForPresentation);
    }

#ifdef FFX_PLATFORM_WINDOWS
    presentInfo.resetTimer              = pacingResetCondition;
    pacingResetCondition                = false;
    presentInfo.scheduledInterpolations = entry;
    LeaveCriticalSection(&presentInfo.scheduledFrameCriticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    schedulePacingEntry(&presentInfo, presentInfo.scheduledInterpolations, entry, "interpolation");
#endif

    // Set event to kick off async CPU present thread
#ifdef FFX_PLATFORM_WINDOWS
    SetEvent(presentInfo.presentEvent);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_lock(&presentInfo.presentMutex);
    presentInfo.presentEventSignaled = true;
    pthread_cond_signal(&presentInfo.presentCond);
    pthread_mutex_unlock(&presentInfo.presentMutex);

    if (!IsRenderDocLoaded() && presentInfo.compositionMode == FGSwapchainCompositionMode::eComposeOnPresentQueue && entry.numFramesToPresent > 0 &&
        FramePacing::shouldHoldPresentUntilP1(presentInfo.displayExpectedIntervalNs.load(std::memory_order_relaxed)))
    {
        pthread_mutex_lock(&presentInfo.interpolationMutex);
        while (!presentInfo.interpolationEventSignaled && !presentInfo.shutdown.load(std::memory_order_acquire))
            pthread_cond_wait(&presentInfo.interpolationCond, &presentInfo.interpolationMutex);
        pthread_mutex_unlock(&presentInfo.interpolationMutex);
    }
#endif
    // GPU completion precedes vkQueuePresentKHR returning through a capture layer. Keep the
    // application's next frame from overlapping capture serialization and resource cleanup.
    // Neither presenter path takes criticalSection, and the scheduled-frame lock is released.
    if (IsRenderDocLoaded() && entry.numFramesToPresent > 0)
    {
        const uint64_t               completedValue = entry.numFramesSentForPresentationBase + entry.numFramesToPresent;
        std::unique_lock<std::mutex> lock(presentInfo.capturePresentMutex);
        presentInfo.capturePresentCondition.wait(lock, [&]() { return presentInfo.capturePresentCompletedValue >= completedValue; });
    }

    return presentInfo.lastPresentResult.load();
}

void FrameInterpolationSwapChainVK::registerUiResource(const FfxResource& uiResource, uint32_t flags)
{
#ifdef FFX_PLATFORM_WINDOWS
    EnterCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_lock(&criticalSection);
#endif

    presentInfo.currentUiSurface   = uiResource;
    presentInfo.uiCompositionFlags = flags;
    if (nullptr == uiResource.resource)
        presentInfo.uiCompositionFlags &= ~FFX_UI_COMPOSITION_FLAG_ENABLE_INTERNAL_UI_DOUBLE_BUFFERING;
#ifdef FFX_PLATFORM_WINDOWS
    LeaveCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_unlock(&criticalSection);
#endif
}

void FrameInterpolationSwapChainVK::setWaitCallback(FfxWaitCallbackFunc waitCallbackFunc)
{
    presentInfo.waitCallback = waitCallbackFunc;
}

void FrameInterpolationSwapChainVK::getGpuMemoryUsage(FfxEffectMemoryUsage* vramUsage)
{
    vramUsage->totalUsageInBytes     = totalUsageInBytes;
    vramUsage->aliasableUsageInBytes = aliasableUsageInBytes;
}

void FrameInterpolationSwapChainVK::setNextFrameID(uint64_t frameID)
{
#ifdef FFX_PLATFORM_WINDOWS
    EnterCriticalSection(&criticalSectionUpdateConfig);
    EnterCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_lock(&criticalSectionUpdateConfig);
    pthread_mutex_lock(&criticalSection);
#endif

    // queuePresent reapplies this configuration before scheduling each entry.
    // Keep both copies synchronized so that reapply does not restore frame ID 0.
    nextFrameGenerationConfig.frameID = frameID;
    currentFrameID                    = frameID;

#ifdef FFX_PLATFORM_WINDOWS
    LeaveCriticalSection(&criticalSection);
    LeaveCriticalSection(&criticalSectionUpdateConfig);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_unlock(&criticalSection);
    pthread_mutex_unlock(&criticalSectionUpdateConfig);
#endif
}

#ifdef FFX_PLATFORM_WINDOWS
void FrameInterpolationSwapChainVK::setFramePacingTuning(const FfxSwapchainFramePacingTuning* framePacingTuning)
{
    presentInfo.safetyMarginInSec = static_cast<double>(framePacingTuning->safetyMarginInMs) / 1000.0;
    presentInfo.varianceFactor    = static_cast<double>(framePacingTuning->varianceFactor);
}
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
bool FrameInterpolationSwapChainVK::setFramePacingTuning(const FfxSwapchainFramePacingTuning* framePacingTuning)
{
    if (!framePacingTuning || !std::isfinite(framePacingTuning->safetyMarginInMs) || framePacingTuning->safetyMarginInMs < 0 ||
        framePacingTuning->safetyMarginInMs > 50 || !std::isfinite(framePacingTuning->varianceFactor) || framePacingTuning->varianceFactor < 0 ||
        framePacingTuning->varianceFactor > 1)
    {
        NGLayerLog(NGLayerLogLevel::Warning, "[FISwapchain] Invalid frame pacing tuning; retaining previous settings");
        return false;
    }
    presentInfo.safetyMarginInSec = static_cast<double>(framePacingTuning->safetyMarginInMs) / 1000.0;
    presentInfo.varianceFactor = static_cast<double>(framePacingTuning->varianceFactor);
    presentInfo.allowHybridSpin = framePacingTuning->allowHybridSpin;
    presentInfo.hybridSpinTime = framePacingTuning->hybridSpinTime;
    NGLayerLog(NGLayerLogLevel::Info,
               "[FISwapchain] Wait tuning: hybrid=%u spinUnits=%u; allowWaitForSingleObjectOnFence=%u "
               "is Win32-fence-only, Vulkan timeline waits always use blocking vkWaitSemaphores",
               framePacingTuning->allowHybridSpin ? 1u : 0u,
               framePacingTuning->hybridSpinTime,
               framePacingTuning->allowWaitForSingleObjectOnFence ? 1u : 0u);
    return true;
}
#endif

VkResult FrameInterpolationSwapChainVK::queuePresentNonInterpolated(
    VkCommands* pCommands, uint32_t imageIndex, SubmissionSemaphores& semaphoresToWait, bool releasedReplacement, VkFence presentFence)
{
    if (pCommands == nullptr)
    {
        // Pool exhausted (already logged inside VulkanCommandPool::get()); nothing safe to present
        // this frame without a command list.
        return VK_ERROR_OUT_OF_POOL_MEMORY;
    }

    SubmissionSemaphores semaphoresToSignal;
    const uint64_t       nextPresent = framesSentForPresentation + 1;
    semaphoresToSignal.add(presentInfo.replacementBufferSemaphore, nextPresent);
    semaphoresToSignal.add(presentInfo.frameRenderedSemaphores[imageIndex]);  // not a timeline semaphore

    semaphoresToSignal.add(presentInfo.presentSemaphore, nextPresent);
    const VkResult submitted = pCommands->execute(semaphoresToWait, semaphoresToSignal);
    if (submitted != VK_SUCCESS)
        return finishCopySubmit(&presentInfo, framesSentForPresentation, submitted);
    framesSentForPresentation             = nextPresent;
    presentInfo.lastPresentSemaphoreValue = nextPresent;
    if (releasedReplacement)
        replacementSwapBuffers[replacementSwapBufferIndex].ownedByPresentQueue = true;

    VkResult presentRes = presentToSwapChain(&presentInfo, imageIndex, 0, PacingData::Real, currentFrameID, 1, presentFence);
    FFX_ASSERT_MESSAGE_FORMAT(presentRes == VK_SUCCESS || presentRes == VK_SUBOPTIMAL_KHR || presentRes == VK_ERROR_OUT_OF_DATE_KHR,
                              "[queuePresentNonInterpolated] present failed with error %d",
                              presentRes);

    semaphoresToWait.add(presentInfo.presentSemaphore, framesSentForPresentation);
    VkResult res = presentInfo.gameQueue.submit(VK_NULL_HANDLE, semaphoresToWait, semaphoresToSignal);
    FFX_ASSERT_MESSAGE_FORMAT(res == VK_SUCCESS, "[queuePresentNonInterpolated] game queue submit failed with error %d", res);

    return presentRes;
}

VkResult FrameInterpolationSwapChainVK::presentPassthrough(uint32_t              imageIndex,
                                                           VkCommands*           ownershipList,
                                                           VkCommands*           passthroughList,
                                                           SubmissionSemaphores& gameQueueWait,
                                                           SubmissionSemaphores& gameQueueSignal,
                                                           SubmissionSemaphores& presentQueueWait,
                                                           VkFence               presentFence)
{
    const ImageState ReplacementBufferTransferState = getReplacementBufferTransferState(presentInfo);
    VkImage          srcImage                       = replacementSwapBuffers[replacementSwapBufferIndex].image;
    VkImage          dstImage                       = presentInfo.realSwapchainImages[imageIndex];

    ImageBarrierHelper imageBarriers;

    // replacement buffer barrier
    VkImageMemoryBarrier srcBarrier = getImageMemoryBarrier(
        srcImage,
        ReplacementBufferTransferState.accessMask,
        VK_ACCESS_TRANSFER_READ_BIT,
        ReplacementBufferTransferState.layout,
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        presentInfo.gameQueue
            .familyIndex,  // if game queue and present queue families are different, this will automatically be a queue family ownership transfer barrier)
        presentInfo.presentQueue.familyIndex);

    if (presentInfo.presentQueue.familyIndex != presentInfo.gameQueue.familyIndex)
    {
        // queue family ownership transfer for replacement buffer
        // srcBarrier needs to be executed on the game queue
        VkCommandBuffer ownershipCommandBuffer = ownershipList->reset();

        ImageBarrierHelper ownershipBarriers;
        ownershipBarriers.add(srcBarrier);
        ownershipBarriers.record(ownershipCommandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

        VkResult res = ownershipList->execute(gameQueueWait, gameQueueSignal);
        if (res != VK_SUCCESS)
        {
            passthroughList->unoccupy();
            return finishCopySubmit(&presentInfo, framesSentForPresentation, res);
        }
    }
    else
    {
        // just wait/signal the semaphores
        VkResult res = presentInfo.gameQueue.submit(VK_NULL_HANDLE, gameQueueWait, gameQueueSignal);
        if (res != VK_SUCCESS)
        {
            passthroughList->unoccupy();
            return finishCopySubmit(&presentInfo, framesSentForPresentation, res);
        }
    }
    ++gameSemaphoreValue;

    VkCommandBuffer passthroughCommandBuffer = passthroughList->reset();

    // real swapchain buffer (that was just acquried) barrier
    VkImageMemoryBarrier dstBarrier =
        getImageMemoryBarrier(dstImage, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    // change layout for copy & queue family ownership transfer (if necessary)
    ImageBarrierHelper preCopyBarriers;
    if (presentInfo.presentQueue.familyIndex != presentInfo.gameQueue.familyIndex || srcBarrier.oldLayout != srcBarrier.newLayout)
        preCopyBarriers.add(srcBarrier);
    preCopyBarriers.add(dstBarrier);
    preCopyBarriers.record(passthroughCommandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

    // copy
    recordCopy(passthroughCommandBuffer, srcImage, dstImage, presentInfo.realSwapchainImageDescription.width, presentInfo.realSwapchainImageDescription.height);

    // set real swapchain buffer to present layout
    dstBarrier = getImageMemoryBarrier(dstImage, VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);

    ImageBarrierHelper postCopyBarriers;
    if (presentInfo.presentQueue.familyIndex != presentInfo.gameQueue.familyIndex)
    {
        // Release replacement buffer ownership back to gameQueue; acquireNextImage will re-acquire
        // and restore its layout on gameQueue (safe for transfer-only present queues).
        postCopyBarriers.add(srcImage,
                             VK_ACCESS_TRANSFER_READ_BIT,
                             0,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             presentInfo.presentQueue.familyIndex,
                             presentInfo.gameQueue.familyIndex);
    }
    else
    {
        // revert replacement buffer to shader read layout
        flipBarrier(srcBarrier);
        postCopyBarriers.add(srcBarrier);
    }
    postCopyBarriers.add(dstBarrier);
    postCopyBarriers.record(
        passthroughCommandBuffer,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        presentInfo.presentQueue.familyIndex != presentInfo.gameQueue.familyIndex ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

    return queuePresentNonInterpolated(
        passthroughList, imageIndex, presentQueueWait, presentInfo.presentQueue.familyIndex != presentInfo.gameQueue.familyIndex, presentFence);
}

VkResult FrameinterpolationPresentInfo::acquireNextRealImage(uint32_t& imageIndex, VkSemaphore& acquireSemaphore)
{
    acquireSemaphore = acquireSemaphores[nextAcquireSemaphoreIndex];
#ifdef FFX_PLATFORM_WINDOWS
    EnterCriticalSection(&swapchainCriticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_lock(&swapchainMutex);
#endif
    VkResult res = FiVulkanWrapper().vkAcquireNextImageKHR(device, realSwapchain, UINT64_MAX, acquireSemaphore, VK_NULL_HANDLE, &imageIndex);
#ifdef FFX_PLATFORM_WINDOWS
    LeaveCriticalSection(&swapchainCriticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_unlock(&swapchainMutex);
#endif

    // only increment on success
    // VK_NOT_READY shouldn't be returned according to the Vulkan spec, as timeout isn't 0
    // https://registry.khronos.org/vulkan/specs/latest/html/vkspec.html#vkAcquireNextImageKHR
    // but in practice, it happens...
    if (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR || res == VK_NOT_READY || res == VK_TIMEOUT)
    {
        nextAcquireSemaphoreIndex = (nextAcquireSemaphoreIndex + 1) % FFX_FRAME_INTERPOLATION_SWAP_CHAIN_MAX_ACQUIRE_SEMAPHORE_COUNT;
    }

    return res;
}

VkResult FrameInterpolationSwapChainVK::queuePresent(VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
{
    if (queue == VK_NULL_HANDLE || pPresentInfo == nullptr)
    {
        return VK_INCOMPLETE;
    }

    auto writePresentResult = [&](VkResult result) -> VkResult {
        if (pPresentInfo->pResults != nullptr && pPresentInfo->swapchainCount > 0)
            pPresentInfo->pResults[0] = result;
        return result;
    };

    if (pPresentInfo->swapchainCount == 0 || pPresentInfo->pImageIndices == nullptr ||
        (pPresentInfo->waitSemaphoreCount > 0 && pPresentInfo->pWaitSemaphores == nullptr))
    {
        NGLayerLog(NGLayerLogLevel::Error,
                   "[FISwapchain] Rejecting invalid VkPresentInfoKHR (swapchainCount=%u, pImageIndices=%p, waitSemaphoreCount=%u, pWaitSemaphores=%p)",
                   pPresentInfo->swapchainCount,
                   static_cast<const void*>(pPresentInfo->pImageIndices),
                   pPresentInfo->waitSemaphoreCount,
                   static_cast<const void*>(pPresentInfo->pWaitSemaphores));
        return writePresentResult(VK_ERROR_OUT_OF_HOST_MEMORY);
    }

    const PresentPNextScanResult pNextScan = scanPresentPNextChain(pPresentInfo->pNext);
    if (pNextScan.hasUnsupportedNodes && !loggedUnsupportedPresentPNext.exchange(true, std::memory_order_relaxed))
    {
        NGLayerLog(NGLayerLogLevel::Warning, "[FISwapchain] Ignoring unsupported VkPresentInfoKHR::pNext chain on FI swapchain present");
    }

    VkResult res = waitForCopySubmit(presentInfo, UINT64_MAX);
    if (res != VK_SUCCESS)
        return writePresentResult(res);

    setFrameGenerationConfig(&nextFrameGenerationConfig);
#ifdef FFX_PLATFORM_WINDOWS
    EnterCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_lock(&criticalSection);
#endif

    uint32_t currentBackBufferIndex = replacementSwapBufferIndex;

    // ensure that we aren't running too ahead of the
    FFX_ASSERT_MESSAGE(pPresentInfo->pImageIndices[0] == replacementSwapBufferIndex,
                       "Presented image and internal replacement swap buffer index aren't in sync.");

    // first determine which codepath to run
    bool bRunInterpolation = true;

    // determine what present path to execute
    // Select direct output only for the matching slot; consume the request once.
    const bool hadDirectOutputPending = directOutputPending;
    const bool directOutputSlotMatch  = directOutputBufferIndex == interpolationBufferIndex;
    const bool directOutputForFrame   = hadDirectOutputPending && directOutputSlotMatch;
    directOutputPending               = false;

    const bool hasPresentFence         = pNextScan.presentFence != VK_NULL_HANDLE;
    const bool fgCallbackConfigured    = frameGenerationCallback != nullptr;
    const bool fgCommandListConfigured = registeredInterpolationCommandLists[currentBackBufferIndex] != nullptr;
    bool       runInterpolation        = !hasPresentFence && interpolationEnabled && (fgCallbackConfigured || fgCommandListConfigured);

    // Verify integrity of internal UI resource
    bool needUICopy = false;
    if (verifyUiDuplicateResource())
    {
        // check here if the UI resource will have to be copied to the internal resource
        needUICopy = ((presentInfo.uiCompositionFlags & FFX_UI_COMPOSITION_FLAG_ENABLE_INTERNAL_UI_DOUBLE_BUFFERING) != 0) &&
                     (presentInfo.currentUiSurface.resource != VK_NULL_HANDLE);
    }

    // In capture mode, do not put a wait for the previous real-frame composition on the GPU
    // while its presenter may be inside the generated-frame present. RenderDoc can drain queues
    // there, and the real composition is only submitted after that present returns. Waiting here
    // leaves the presenter free to finish both frames. The presenter does not take criticalSection; we
    // do not hold its scheduled-frame or queue-submission locks. Keep the GPU waits below for
    // memory visibility; their values will already have been signalled.
    static const bool renderDocLoaded = IsRenderDocLoaded();
    if (renderDocLoaded && previousFrameWasInterpolated)
    {
        const VkSemaphoreWaitInfo waitInfo = {
            VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &presentInfo.compositionSemaphore, &framesSentForPresentation};
        const VkResult waitResult = FiVulkanWrapper().vkWaitSemaphores(presentInfo.device, &waitInfo, UINT64_MAX);
        if (waitResult != VK_SUCCESS)
        {
            NGLayerLog(NGLayerLogLevel::Error, "Waiting for previous composition failed: %d", static_cast<int>(waitResult));
#ifdef FFX_PLATFORM_WINDOWS
            LeaveCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
            pthread_mutex_unlock(&criticalSection);
#endif
            return writePresentResult(waitResult);
        }
    }

    if (runInterpolation && !spawnPresenterThread())
    {
        runInterpolation = false;
    }

    if (!runInterpolation && previousFrameWasInterpolated)
    {
        waitForPresents();
        killPresenterThread();
        waitForQueuesAndDeviceIdle();
        frameInterpolationResetCondition = true;
        pacingResetCondition             = true;
    }

    VkPresentInfoKHR effectivePresentInfo      = *pPresentInfo;
    uint64_t         drainedWaitSemaphoreValue = 0;
    VkResult         drainRes                  = VK_SUCCESS;
    while (effectivePresentInfo.waitSemaphoreCount > SubmissionSemaphores::MaxExternalWaitCount)
    {
        SubmissionSemaphores drainWait;
        if (drainedWaitSemaphoreValue != 0)
            drainWait.add(presentInfo.gameSemaphore, drainedWaitSemaphoreValue);
        for (uint32_t i = 0; i < SubmissionSemaphores::MaxExternalWaitCount; ++i)
            drainWait.add(effectivePresentInfo.pWaitSemaphores[i]);

        SubmissionSemaphores drainSignal;
        const uint64_t       nextGameSemaphoreValue = gameSemaphoreValue + 1;
        drainSignal.add(presentInfo.gameSemaphore, nextGameSemaphoreValue);

        drainRes = presentInfo.gameQueue.submit(VK_NULL_HANDLE, drainWait, drainSignal);
        if (drainRes != VK_SUCCESS)
            break;

        gameSemaphoreValue        = nextGameSemaphoreValue;
        drainedWaitSemaphoreValue = nextGameSemaphoreValue;
        effectivePresentInfo.pWaitSemaphores += SubmissionSemaphores::MaxExternalWaitCount;
        effectivePresentInfo.waitSemaphoreCount -= SubmissionSemaphores::MaxExternalWaitCount;
    }

    if (drainRes != VK_SUCCESS)
    {
        res = finishCopySubmit(&presentInfo, framesSentForPresentation, drainRes);
    }
    else if (runInterpolation)
    {
#ifdef FFX_PLATFORM_WINDOWS
        WaitForSingleObject(presentInfo.interpolationEvent, INFINITE);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
        pthread_mutex_lock(&presentInfo.interpolationMutex);
        while (!presentInfo.interpolationEventSignaled)
            pthread_cond_wait(&presentInfo.interpolationCond, &presentInfo.interpolationMutex);
        presentInfo.interpolationEventSignaled = false;
        pthread_mutex_unlock(&presentInfo.interpolationMutex);
#endif
        res = presentInterpolated(&effectivePresentInfo, currentBackBufferIndex, needUICopy, directOutputForFrame, drainedWaitSemaphoreValue);
    }
    else
    {
        // Without interpolation, copy and present the application image without an
        // additional UI composition callback. Wait for image acquisition before copying.

        // if there are some semaphores the present was supposed to wait on, let the game queue wait on them
        SubmissionSemaphores gameQueueWait;
        addPresentInfoSemaphores(&effectivePresentInfo, gameQueueWait, presentInfo.gameSemaphore, drainedWaitSemaphoreValue);

        // game queue will increment the gameSemaphore
        // we don't signal here because some queue family ownership transfer might be needed
        SubmissionSemaphores gameQueueSignal;
        gameQueueSignal.add(presentInfo.gameSemaphore, gameSemaphoreValue + 1);

        // present queue should wait for the game queue to be finished
        SubmissionSemaphores presentQueueWait;  // wait on the present queue
        presentQueueWait.add(presentInfo.gameSemaphore, gameSemaphoreValue + 1);

        VkCommands* ownershipList   = nullptr;
        VkCommands* passthroughList = presentInfo.commandPool.get(presentInfo.device, presentInfo.presentQueue, "passthroughList");
        const bool  needOwnership   = presentInfo.presentQueue.familyIndex != presentInfo.gameQueue.familyIndex;
        if (passthroughList != nullptr && needOwnership)
        {
            ownershipList = presentInfo.commandPool.get(presentInfo.device, presentInfo.gameQueue, "ownershipList");
            if (ownershipList == nullptr)
            {
                passthroughList->unoccupy();
                passthroughList = nullptr;
            }
        }

        uint32_t    imageIndex       = 0;
        VkSemaphore acquireSemaphore = VK_NULL_HANDLE;

        VkResult acquireRes = passthroughList != nullptr ? presentInfo.acquireNextRealImage(imageIndex, acquireSemaphore) : VK_ERROR_OUT_OF_POOL_MEMORY;
        FFX_ASSERT_MESSAGE_FORMAT(acquireRes == VK_SUCCESS || acquireRes == VK_SUBOPTIMAL_KHR || acquireRes == VK_ERROR_OUT_OF_DATE_KHR ||
                                      acquireRes == VK_NOT_READY || acquireRes == VK_TIMEOUT || acquireRes == VK_ERROR_OUT_OF_POOL_MEMORY,
                                  "[queuePresent] acquiring next image failed with error %d",
                                  acquireRes);
        if (acquireRes == VK_SUCCESS || acquireRes == VK_SUBOPTIMAL_KHR)
        {
            // composition queue should wait until the image is available to render into it
            if (presentInfo.compositionMode == FGSwapchainCompositionMode::eComposeOnPresentQueue)
            {
                presentQueueWait.add(acquireSemaphore);
            }
            else if (presentInfo.compositionMode == FGSwapchainCompositionMode::eComposeOnGameQueue)
            {
                gameQueueWait.add(acquireSemaphore);
            }

            // If no interpolation, go presentPassthrough directly.
            res = presentPassthrough(imageIndex, ownershipList, passthroughList, gameQueueWait, gameQueueSignal, presentQueueWait, pNextScan.presentFence);
        }
        else
        {
            if (passthroughList != nullptr)
                passthroughList->unoccupy();
            if (ownershipList != nullptr)
                ownershipList->unoccupy();

            // A skipped present still needs a completion for UI retirement and
            // configuration drains, not only replacement-buffer reuse.
            const uint64_t completion = AddSkippedPresentCompletion(
                gameQueueWait, gameQueueSignal, presentInfo.presentSemaphore, presentInfo.replacementBufferSemaphore, framesSentForPresentation);
            const VkResult submitRes = presentInfo.gameQueue.submit(VK_NULL_HANDLE, gameQueueWait, gameQueueSignal);
            if (submitRes == VK_SUCCESS)
            {
                ++gameSemaphoreValue;
                presentInfo.lastPresentSemaphoreValue = framesSentForPresentation = completion;
                res = acquireRes == VK_ERROR_OUT_OF_POOL_MEMORY ? finishCopySubmit(&presentInfo, framesSentForPresentation, acquireRes) : acquireRes;
            }
            else
                res = finishCopySubmit(&presentInfo, framesSentForPresentation, submitRes);
        }
    }

    const bool didInterpolate    = (drainRes == VK_SUCCESS) && runInterpolation;
    previousFrameWasInterpolated = didInterpolate;
    if (!didInterpolate)
        uiReplacementBuffer.availabilitySemaphoreValue = 0;

    replacementSwapBuffers[currentBackBufferIndex].availabilitySemaphoreValue = framesSentForPresentation;

    // Unregister any potential command list
    if (!didInterpolate && registeredInterpolationCommandLists[currentBackBufferIndex] != nullptr)
    {
        registeredInterpolationCommandLists[currentBackBufferIndex]->drop();
    }
    registeredInterpolationCommandLists[currentBackBufferIndex] = nullptr;
    presentCount++;
    interpolationBufferIndex = presentCount % FFX_COUNTOF(interpolationOutputs);

    // update active backbuffer and block when no buffer is available
    replacementSwapBufferIndex = presentCount % gameBufferCount;

#ifdef FFX_PLATFORM_WINDOWS
    LeaveCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_unlock(&criticalSection);
#endif

    if (const VkResult failure = waitForCopySubmit(presentInfo, replacementSwapBuffers[replacementSwapBufferIndex].availabilitySemaphoreValue);
        failure != VK_SUCCESS)
        return writePresentResult(failure);
    waitForSemaphoreValue(presentInfo.device,
                          presentInfo.replacementBufferSemaphore,
                          replacementSwapBuffers[replacementSwapBufferIndex].availabilitySemaphoreValue,
                          UINT64_MAX,
                          presentInfo.waitCallback);

    return writePresentResult(res);
}

bool FrameInterpolationSwapChainVK::spawnPresenterThread()
{
#ifdef FFX_PLATFORM_WINDOWS
    if (interpolationThreadHandle == NULL)
    {
        // Shutdown wake-ups must not become work or extra permits after restart.
        ResetEvent(presentInfo.presentEvent);
        ResetEvent(presentInfo.pacerEvent);
        ResetEvent(presentInfo.interpolationEvent);
        presentInfo.scheduledInterpolations.invalidate();
        presentInfo.scheduledPresents.invalidate();
        presentInfo.shutdown      = false;
        interpolationThreadHandle = CreateThread(nullptr, 0, interpolationThread, reinterpret_cast<void*>(&presentInfo), 0, nullptr);

        FFX_ASSERT(interpolationThreadHandle != NULL);

        if (interpolationThreadHandle != 0)
        {
            SetThreadPriority(interpolationThreadHandle, THREAD_PRIORITY_HIGHEST);
            SetThreadDescription(interpolationThreadHandle, L"AMD FSR Interpolation Thread");
        }
        SetEvent(presentInfo.interpolationEvent);  // unlocks the queuePresent method
    }

    return interpolationThreadHandle != NULL;
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    if (interpolationThreadHandle == 0)
    {
        presentInfo.presentEventSignaled = false;
        presentInfo.pacerEventSignaled = false;
        presentInfo.scheduledInterpolations.take();
        presentInfo.scheduledPresents.take();
        {
            std::lock_guard<std::mutex> takeLock(presentInfo.entryTakeMutex);
            presentInfo.nextPresentScheduleSequence = 0;
            presentInfo.lastTakenPresentSequence = 0;
            presentInfo.shutdown.store(false, std::memory_order_release);
        }
        pthread_create(&interpolationThreadHandle, nullptr, interpolationThread, reinterpret_cast<void*>(&presentInfo));
        FFX_ASSERT(interpolationThreadHandle != 0);

        if (interpolationThreadHandle != 0)
        {
            struct sched_param sch_params;
            sch_params.sched_priority = sched_get_priority_max(SCHED_FIFO);
            pthread_setschedparam(interpolationThreadHandle, SCHED_FIFO, &sch_params);
            pthread_setname_np(interpolationThreadHandle, "Interpolation");
        }

        pthread_mutex_lock(&presentInfo.interpolationMutex);
        presentInfo.interpolationEventSignaled = true;
        pthread_cond_signal(&presentInfo.interpolationCond);
        pthread_mutex_unlock(&presentInfo.interpolationMutex);
    }

    return interpolationThreadHandle != 0;
#endif
}

bool FrameInterpolationSwapChainVK::killPresenterThread()
{
#ifdef FFX_PLATFORM_WINDOWS
    if (interpolationThreadHandle != NULL)
    {
        // prepare present CPU thread for shutdown
        presentInfo.shutdown = true;

        // signal event to allow thread to finish
        SetEvent(presentInfo.presentEvent);
        WaitForSingleObject(interpolationThreadHandle, INFINITE);
        SafeCloseHandle(interpolationThreadHandle);
    }

    return interpolationThreadHandle == NULL;
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    if (interpolationThreadHandle != 0)
    {
        // prepare present CPU thread for shutdown
        {
            std::lock_guard<std::mutex> takeLock(presentInfo.entryTakeMutex);
            presentInfo.shutdown.store(true, std::memory_order_release);
        }
        presentInfo.entryTakeCondition.notify_all();

        // signal event to allow thread to finish
        pthread_mutex_lock(&presentInfo.presentMutex);
        presentInfo.presentEventSignaled = true;
        pthread_cond_signal(&presentInfo.presentCond);
        pthread_mutex_unlock(&presentInfo.presentMutex);

        // Wait for thread to actually finish (equivalent to WaitForSingleObject)
        pthread_join(interpolationThreadHandle, nullptr);
        interpolationThreadHandle = 0;
    }

    return interpolationThreadHandle == 0;
#endif
}

void FrameInterpolationSwapChainVK::setHdrMetadata(VkDevice device, const VkHdrMetadataEXT* pMetadata)
{
    if (pMetadata != nullptr)
    {
        if (vkSetHdrMetadataEXTProc != nullptr)
            vkSetHdrMetadataEXTProc(device, 1, &presentInfo.realSwapchain, pMetadata);
    }
}

uint64_t FrameInterpolationSwapChainVK::getLastPresentCount()
{
    return presentInfo.realPresentCount;
}

VkResult FrameInterpolationSwapChainVK::getRefreshCycleDuration(VkRefreshCycleDurationGOOGLE* pDisplayTimingProperties) const
{
    if (!pDisplayTimingProperties)
        return VK_ERROR_OUT_OF_HOST_MEMORY;

    // Vulkan vkGetDeviceProcAddr returns a type-erased PFN_vkVoidFunction pointer that must be cast to PFN_vkGetRefreshCycleDurationGOOGLE.
    auto getRefreshCycleDuration =
        reinterpret_cast<PFN_vkGetRefreshCycleDurationGOOGLE>(FiVulkanWrapper().vkGetDeviceProcAddr(presentInfo.device, "vkGetRefreshCycleDurationGOOGLE"));
    if (!getRefreshCycleDuration)
    {
        NGLayerLog(NGLayerLogLevel::Warning, "[FISwapchain] Refresh cycle query is not supported");
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }

    VkRefreshCycleDurationGOOGLE properties{};
    const VkResult               result = getRefreshCycleDuration(presentInfo.device, presentInfo.realSwapchain, &properties);
    if (result != VK_SUCCESS)
    {
        NGLayerLog(NGLayerLogLevel::Warning, "[FISwapchain] Refresh cycle query failed (result=%d)", static_cast<int>(result));
        return result;
    }

    *pDisplayTimingProperties = properties;
    return VK_SUCCESS;
}

VkCommandBuffer FrameInterpolationSwapChainVK::getInterpolationCommandList()
{
#ifdef FFX_PLATFORM_WINDOWS
    EnterCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_lock(&criticalSection);
#endif

    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;

    // store active backbuffer index to the command list, used to verify list usage later
    if (interpolationEnabled)
    {
        uint32_t currentBackBufferIndex = replacementSwapBufferIndex;

        VkCommands* registeredCommands = registeredInterpolationCommandLists[currentBackBufferIndex];

        // drop if already existing
        if (registeredCommands != nullptr)
        {
            registeredCommands->drop();
        }

        registeredCommands = presentInfo.commandPool.get(presentInfo.device, presentInfo.interpolationQueue, "getInterpolationCommandList");
        if (registeredCommands != nullptr)
        {
            commandBuffer = registeredCommands->reset();

            registeredInterpolationCommandLists[currentBackBufferIndex] = registeredCommands;
        }
        else
        {
            // Pool exhausted (already logged inside get()); the previous entry was already
            // dropped above, so make sure the stale pointer isn't reused by dispatchInterpolationCommands.
            registeredInterpolationCommandLists[currentBackBufferIndex] = nullptr;
        }
    }

#ifdef FFX_PLATFORM_WINDOWS
    LeaveCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_unlock(&criticalSection);
#endif

    return commandBuffer;
}

VkResult FrameInterpolationSwapChainVK::submitCompositionOnGameQueue(const PacingData& entry)
{
    VkResult res = VK_SUCCESS;

    FFX_ASSERT_MESSAGE(entry.numFramesToPresent > 0, "[submitCompositionOnGameQueue] need at least one frame to present");
    if (entry.numFramesToPresent > 0)
    {
        SubmissionSemaphores toWait;
        toWait.add(presentInfo.gameSemaphore, entry.gameSemaphoreValue);

        bool uiSurfaceTransfered = true;  // the UI surface is already on the game queue. so there is no need to transition it

        for (uint32_t frameType = 0; frameType < PacingData::FrameType::Count; frameType++)
        {
            const PacingData::FrameInfo& frameInfo = entry.frames[frameType];
            if (frameInfo.doPresent)
            {
                VkCommands* debugCommandList   = nullptr;
                VkCommands* presentCommandList = nullptr;
                if (!acquireCompositeCommandLists(&presentInfo, &entry, presentInfo.gameQueue, debugCommandList, presentCommandList))
                {
                    FFX_ASSERT_MESSAGE(false, "compositeSwapChainFrame failed to acquire command lists");
                    return VK_ERROR_OUT_OF_POOL_MEMORY;
                }

                SubmissionSemaphores toSignal;

                // unused value
                uint32_t realSwapchainImageIndex = 0;

                res = compositeSwapChainFrame(&presentInfo,
                                              &entry,
                                              (PacingData::FrameType)frameType,
                                              realSwapchainImageIndex,
                                              presentInfo.gameQueue,
                                              debugCommandList,
                                              presentCommandList,
                                              toWait,
                                              toSignal,
                                              uiSurfaceTransfered);
                FFX_ASSERT_MESSAGE_FORMAT(res == VK_SUCCESS, "compositeSwapChainFrame failed with error %d", res);
                if (res != VK_SUCCESS)
                    return res;
            }
        }

        // if no frame was presented, we still need to update the semaphore
        if (toWait.count > 0)
        {
            SubmissionSemaphores sema;
            res = presentInfo.gameQueue.submit(VK_NULL_HANDLE, toWait, sema);
        }
    }

    return res;
}

bool FrameInterpolationSwapChainVK::verifyUiDuplicateResource()
{
    VkResult res = VK_SUCCESS;

    const VkAllocationCallbacks* pAllocator = nullptr;  // we don't have it at this point

    VkImage                uiResource     = static_cast<VkImage>(presentInfo.currentUiSurface.resource);
    FfxResourceDescription uiResourceDesc = presentInfo.currentUiSurface.description;

    if ((0 == (presentInfo.uiCompositionFlags & FFX_UI_COMPOSITION_FLAG_ENABLE_INTERNAL_UI_DOUBLE_BUFFERING)) || (VK_NULL_HANDLE == uiResource))
    {
        if (uiReplacementBuffer.image != VK_NULL_HANDLE)
        {
            // Passthrough advances the present timeline, but not the composition
            // timeline. A queued pre-toggle UI handoff can outlive the first
            // disabled present, so its retirement must use the present timeline.
            if (!waitForSemaphoreValue(presentInfo.device, presentInfo.presentSemaphore, framesSentForPresentation, UINT64_MAX, presentInfo.waitCallback))
                return false;
            releaseUiBlitGpuResources(presentInfo.device, nullptr);
            destroyImage(uiReplacementBuffer, pAllocator);
            uiReplacementBuffer = {};
        }
    }
    else
    {
        if (uiReplacementBuffer.image != VK_NULL_HANDLE)
        {
            auto internalDesc = uiReplacementBuffer.description;

            if (uiResourceDesc.format != internalDesc.format || uiResourceDesc.width != internalDesc.width || uiResourceDesc.height != internalDesc.height)
            {
                if (!waitForSemaphoreValue(presentInfo.device, presentInfo.presentSemaphore, framesSentForPresentation, UINT64_MAX, presentInfo.waitCallback))
                    return false;
                releaseUiBlitGpuResources(presentInfo.device, nullptr);
                destroyImage(uiReplacementBuffer, pAllocator);
                uiReplacementBuffer = {};
            }
        }

        if (uiReplacementBuffer.image == VK_NULL_HANDLE)
        {
            VkImageCreateInfo info = {};
            info.sType             = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            info.pNext             = nullptr;
            info.flags             = 0;
            info.imageType         = VK_IMAGE_TYPE_2D;
            info.format            = ffxGetVkFormatFromSurfaceFormat(uiResourceDesc.format);
            info.extent.width      = uiResourceDesc.width;
            info.extent.height     = uiResourceDesc.height;
            info.extent.depth      = 1;
            info.mipLevels         = 1;
            info.arrayLayers       = 1;
            info.samples           = VK_SAMPLE_COUNT_1_BIT;
            info.tiling            = VK_IMAGE_TILING_OPTIMAL;
            info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            info.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;  // queue family ownership transfer will be handled manually

            VkPhysicalDeviceMemoryProperties memProperties;
            FiVulkanWrapper().vkGetPhysicalDeviceMemoryProperties(presentInfo.physicalDevice, &memProperties);

            res = createImage(uiReplacementBuffer, info, uiResourceDesc.format, "AMD FSR Ui Doublebuffer Resource", memProperties, pAllocator);
        }
    }

    return VK_SUCCESS == res;
}

bool FrameInterpolationSwapChainVK::copyUiResource(VkCommandBuffer commandBuffer, bool transferToPresentQueue, VkImageMemoryBarrier* pOutBarrier)
{
    if ((previousFrameWasInterpolated) && (uiReplacementBuffer.image != VK_NULL_HANDLE))
    {
        // Wait host-side for prior composition to finish before overwriting uiReplacementBuffer.
        // Adding a gameQueue GPU wait on compositionSemaphore (signaled by presentQueue) can
        // deadlock if presentQueue is blocked on an application semaphore signaled by gameQueue.
        // A zero availabilitySemaphoreValue means this snapshot image has no prior reader to protect.
        const uint64_t waitValue = uiReplacementBuffer.availabilitySemaphoreValue;
        if (waitValue > 0 && presentInfo.device != VK_NULL_HANDLE && presentInfo.compositionSemaphore != VK_NULL_HANDLE)
        {
            constexpr uint64_t kCompositionWaitTimeoutNs = 5000000000ull;  // 5 s
            uint64_t           compositionValue          = 0;
            const bool         counterReady =
                FiVulkanWrapper().vkGetSemaphoreCounterValue != nullptr &&
                FiVulkanWrapper().vkGetSemaphoreCounterValue(presentInfo.device, presentInfo.compositionSemaphore, &compositionValue) == VK_SUCCESS &&
                compositionValue >= waitValue;
            if (!counterReady)
            {
                const bool compositionFinished =
                    waitForSemaphoreValue(presentInfo.device, presentInfo.compositionSemaphore, waitValue, kCompositionWaitTimeoutNs, presentInfo.waitCallback);
                if (!compositionFinished)
                {
                    NGLayerLog(NGLayerLogLevel::Warning,
                               "[NGLayer][UI] Composition did not complete before UI buffer reuse (wait=%llu); skipping copy",
                               static_cast<unsigned long long>(waitValue));
                    presentInfo.currentUiSurface.resource = nullptr;
                    return false;
                }
            }
        }
    }

    VkImage imageSrc = reinterpret_cast<VkImage>(presentInfo.currentUiSurface.resource);
    VkImage imageDst = uiReplacementBuffer.image;

    // transitions for copy
    VkImageMemoryBarrier srcBarrier = getImageMemoryBarrier(imageSrc,
                                                            getVKAccessFlagsFromResourceState2(presentInfo.currentUiSurface.state),
                                                            VK_ACCESS_TRANSFER_READ_BIT,
                                                            getVKImageLayoutFromResourceState2(presentInfo.currentUiSurface.state),
                                                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                                            VK_QUEUE_FAMILY_IGNORED,
                                                            VK_QUEUE_FAMILY_IGNORED,
                                                            1,   // we only consider the first mip
                                                            1);  // we don't support array

    VkImageMemoryBarrier dstBarrier =
        getImageMemoryBarrier(imageDst, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    ImageBarrierHelper preCopyBarriers;
    preCopyBarriers.add(srcBarrier);
    preCopyBarriers.add(dstBarrier);
    preCopyBarriers.record(commandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

    // copy
    recordCopy(commandBuffer,
               imageSrc,
               imageDst,
               uiReplacementBuffer.description.width,
               uiReplacementBuffer.description.height,
               uiReplacementBuffer.description.depth);

    // transition back to previous state
    flipBarrier(srcBarrier);

    // transition the ui replacement texture to shader read state
    dstBarrier = getImageMemoryBarrier(
        imageDst, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    ImageBarrierHelper postCopyBarriers;
    postCopyBarriers.add(srcBarrier);
    postCopyBarriers.add(dstBarrier);

    if (transferToPresentQueue)
    {
        // NOTE: it might be possible to merge this barrier with dstBarrier above but it needs to be tracked
        VkImageMemoryBarrier owwnershipBarrier = getImageMemoryBarrier(
            imageDst, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        owwnershipBarrier.srcQueueFamilyIndex = presentInfo.gameQueue.familyIndex;
        owwnershipBarrier.dstQueueFamilyIndex = presentInfo.presentQueue.familyIndex;
        postCopyBarriers.add(owwnershipBarrier);
    }

    postCopyBarriers.record(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

    presentInfo.currentUiSurface.resource = nullptr;
    if (pOutBarrier)
        *pOutBarrier = dstBarrier;
    return true;
}
