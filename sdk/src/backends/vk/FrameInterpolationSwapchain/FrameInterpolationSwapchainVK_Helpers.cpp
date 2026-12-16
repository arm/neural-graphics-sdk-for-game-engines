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

#include "FrameInterpolationSwapchainVK_Helpers.h"
#include "NGLayerLogging.h"
#include <FidelityFX/host/backends/vk/vk_wrapper.h>

#include <array>
#include <atomic>
#include <mutex>

#if FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
#include <cerrno>
#include <time.h>
#endif

#ifdef _WIN32
#include <dwmapi.h>
#endif  // #ifdef _WIN32

#if FFX_PLATFORM_ANDROID
#include <android/log.h>
#endif  // #if FFX_PLATFORM_ANDROID

void ReportCommandPoolExhausted(const char* name, uint32_t queueFamilyIndex, size_t capacity)
{
    // Unlike FFX_ASSERT, this diagnostic is not gated by _DEBUG.
    // It uses Error-level logging and is suppressed when logging is Off.
    char msg[192];
    snprintf(msg,
             sizeof(msg),
             "[VulkanCommandPool] Out of command buffers for queue family %u (name=\"%s\"). All %zu buffers still in "
             "flight - increase the Capacity template parameter of VulkanCommandPool.",
             queueFamilyIndex,
             name,
             capacity);

    NGLayerLog(NGLayerLogLevel::Error, "%s", msg);
}

void ReportCommandPoolAbandoned(size_t count, VkResult result)
{
    NGLayerLog(NGLayerLogLevel::Warning,
               "[VulkanCommandPool] Abandoned %zu command lists (result=%d); resources remain allocated until device destruction",
               count,
               static_cast<int>(result));
}

namespace
{
    struct VkQueueMutexSlot
    {
        VkDevice   device = VK_NULL_HANDLE;
        VkQueue    queue  = VK_NULL_HANDLE;
        std::mutex mutex;
    };

    // Lock order: g_queueRegistryMutex is a leaf lock; callers may hold slot mutexes across subsequent lookups.
    std::mutex                                        g_queueRegistryMutex;
    std::array<VkQueueMutexSlot, kMaxTrackedVkQueues> g_queueMutexSlots;
    std::mutex                                        g_overflowQueueMutex;
}  // namespace

std::mutex& GetVkQueueSubmissionMutex(VkQueue queue, VkDevice ownerDevice)
{
    if (queue == VK_NULL_HANDLE)
        return g_overflowQueueMutex;

    std::lock_guard<std::mutex> registryLock(g_queueRegistryMutex);
    VkQueueMutexSlot*           freeSlot = nullptr;
    for (auto& slot : g_queueMutexSlots)
    {
        if (slot.queue == queue)
        {
            if (ownerDevice != VK_NULL_HANDLE && slot.device == VK_NULL_HANDLE)
                slot.device = ownerDevice;
            return slot.mutex;
        }
        if (!freeSlot && slot.queue == VK_NULL_HANDLE)
            freeSlot = &slot;
    }
    if (freeSlot)
    {
        freeSlot->device = ownerDevice;
        freeSlot->queue  = queue;
        return freeSlot->mutex;
    }
    return g_overflowQueueMutex;
}

void ClearVkQueueSubmissionMutexes(VkDevice device)
{
    if (device == VK_NULL_HANDLE)
        return;

    std::lock_guard<std::mutex> registryLock(g_queueRegistryMutex);
    for (auto& slot : g_queueMutexSlots)
    {
        if (slot.device == device)
        {
            slot.device = VK_NULL_HANDLE;
            slot.queue  = VK_NULL_HANDLE;
        }
    }
}

#ifdef FFX_PLATFORM_WINDOWS
void waitForPerformanceCount(const int64_t targetCount)
{
    int64_t currentCount = 0;
    do
    {
        QueryPerformanceCounter(reinterpret_cast<LARGE_INTEGER*>(&currentCount));
    } while (currentCount < targetCount);
}
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
void waitForPerformanceCount(const int64_t targetCount, const bool allowHybridSpin, const uint32_t hybridSpinTime)
{
    if (targetCount <= 0)
        return;

    // Do not allow a malformed tuning value to turn an entire frame into a busy wait.
    const uint32_t  spinMilliseconds = allowHybridSpin ? (hybridSpinTime < 2 ? hybridSpinTime : 2) : 0;
    const int64_t   spinTicks        = static_cast<int64_t>(spinMilliseconds) * 1000000LL;
    const int64_t   blockingDeadline = targetCount > spinTicks ? targetCount - spinTicks : 0;
    struct timespec now              = {};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
    {
        NGLayerLog(NGLayerLogLevel::Error, "[FramePacing] clock_gettime failed (errno=%d).", errno);
        return;
    }
    int64_t currentCount = static_cast<int64_t>(now.tv_sec) * 1000000000LL + now.tv_nsec;
    if (currentCount >= targetCount)
        return;
    if (currentCount < blockingDeadline)
    {
        const struct timespec deadline = {static_cast<time_t>(blockingDeadline / 1000000000LL), static_cast<long>(blockingDeadline % 1000000000LL)};
        int                   result;
        do
        {
            result = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, nullptr);
        } while (result == EINTR);
        if (result != 0)
        {
            // clock_nanosleep returns the error directly, rather than setting errno.
            NGLayerLog(NGLayerLogLevel::Error, "[FramePacing] clock_nanosleep failed (error=%d).", result);
            return;
        }
    }
    if (spinTicks == 0)
        return;
    do
    {
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        {
            NGLayerLog(NGLayerLogLevel::Error, "[FramePacing] clock_gettime failed (errno=%d).", errno);
            return;
        }
        currentCount = static_cast<int64_t>(now.tv_sec) * 1000000000LL + now.tv_nsec;
    } while (currentCount < targetCount);
}
#endif

VkResult VulkanQueue::submit(VkCommandBuffer commandBuffer, SubmissionSemaphores& semaphoresToWait, SubmissionSemaphores& semaphoresToSignal, VkFence fence)
{
    VkSubmitInfo submitInfo         = {};
    submitInfo.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.waitSemaphoreCount   = semaphoresToWait.count;
    submitInfo.pWaitSemaphores      = semaphoresToWait.isEmpty() ? nullptr : semaphoresToWait.semaphoreData();
    submitInfo.pWaitDstStageMask    = semaphoresToWait.isEmpty() ? nullptr : semaphoresToWait.waitStageData();
    submitInfo.signalSemaphoreCount = semaphoresToSignal.count;
    submitInfo.pSignalSemaphores    = semaphoresToSignal.isEmpty() ? nullptr : semaphoresToSignal.semaphoreData();

    if (commandBuffer == VK_NULL_HANDLE)
    {
        submitInfo.commandBufferCount = 0;
        submitInfo.pCommandBuffers    = nullptr;
    }
    else
    {
        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers    = &commandBuffer;
    }

    VkTimelineSemaphoreSubmitInfo timelineSemaphoreSubmitInfo = {};
    if (semaphoresToSignal.count == 0 && semaphoresToWait.count == 0)
    {
        submitInfo.pNext = nullptr;
    }
    else
    {
        timelineSemaphoreSubmitInfo.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        timelineSemaphoreSubmitInfo.pNext                     = nullptr;
        timelineSemaphoreSubmitInfo.waitSemaphoreValueCount   = semaphoresToWait.count;
        timelineSemaphoreSubmitInfo.pWaitSemaphoreValues      = semaphoresToWait.isEmpty() ? nullptr : semaphoresToWait.valueData();
        timelineSemaphoreSubmitInfo.signalSemaphoreValueCount = semaphoresToSignal.count;
        timelineSemaphoreSubmitInfo.pSignalSemaphoreValues    = semaphoresToSignal.isEmpty() ? nullptr : semaphoresToSignal.valueData();

        submitInfo.pNext = &timelineSemaphoreSubmitInfo;
    }

    VkResult res = VK_SUCCESS;
    {
        // External synchronization: serialize against any other submit/present on this same
        // VkQueue (gameQueue/presentQueue/interpolationQueue may alias to the same handle).
        std::unique_lock<std::mutex> queueLock(GetVkQueueSubmissionMutex(queue, device), std::defer_lock);
        if (!queueLock.try_lock())
        {
            queueLock.lock();
        }
        if (submitFunc != nullptr)
            res = submitFunc(1, &submitInfo, fence);
        else
            res = FiVulkanWrapper().vkQueueSubmit(queue, 1, &submitInfo, fence);
    }

    semaphoresToWait.reset();
    semaphoresToSignal.reset();

    return res;
}

VkResult VulkanQueue::submit(VkCommandBuffer commandBuffer, VkSemaphore timelineSemaphore, uint64_t signalValue)
{
    SubmissionSemaphores semaphoresToWait;
    SubmissionSemaphores semaphoresToSignal;

    semaphoresToSignal.add(timelineSemaphore, signalValue);

    return submit(commandBuffer, semaphoresToWait, semaphoresToSignal);
}

VkResult CreateShaderModule(VkDevice device, size_t codeSize, const uint32_t* pCode, VkShaderModule* pModule, const VkAllocationCallbacks* pAllocator)
{
    VkShaderModuleCreateInfo info = {};
    info.sType                    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    info.pNext                    = nullptr;
    info.flags                    = 0;
    info.codeSize                 = codeSize;
    info.pCode                    = pCode;

    return FiVulkanWrapper().vkCreateShaderModule(device, &info, pAllocator, pModule);
}
