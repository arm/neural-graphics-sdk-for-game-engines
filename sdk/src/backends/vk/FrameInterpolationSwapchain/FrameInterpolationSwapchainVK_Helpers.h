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

#pragma once

#include <vulkan/vulkan.h>

#include <FidelityFX/host/backends/vk/ffx_vk.h>
#include <FidelityFX/host/ffx_assert.h>
#include <FidelityFX/host/backends/vk/vk_wrapper.h>

#ifdef FFX_PLATFORM_WINDOWS
#include <Windows.h>
#include <synchapi.h>
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
#include <pthread.h>
#include <math.h>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>

#ifdef FFX_PLATFORM_WINDOWS
void waitForPerformanceCount(const int64_t targetCount);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
// hybridSpinTime uses a 1 ms timer-resolution baseline; the optional spin tail is capped at 2 ms.
void waitForPerformanceCount(int64_t targetCount, bool allowHybridSpin = false, uint32_t hybridSpinTime = 2);
#endif

// Vulkan requires external synchronization of submit/present host access to a VkQueue.
// This registry provides a per-handle mutex for participating calls, including aliased
// SDK queue roles. It does not cover direct application calls or separate registry
// instances in other modules; callers must synchronize such access themselves.
inline constexpr size_t kMaxTrackedVkQueues = 64;

std::mutex& GetVkQueueSubmissionMutex(VkQueue queue, VkDevice ownerDevice = VK_NULL_HANDLE);
void        ClearVkQueueSubmissionMutexes(VkDevice device);

// FI dispatch must bypass the Layer's queue locks and virtual swapchain hooks.
// The neural backend retains the application's independently initialized table.
bool                   InitFiVulkanWrapper(const VkDeviceContext& deviceContext);
void                   ResetFiVulkanWrapper();
const VkFunctionTable& FiVulkanWrapper();

// Report that no usable command buffer was found, independently of FFX_ASSERT/_DEBUG.
// Uses the configured logging sinks and Error-level filter; Off suppresses the report.
void ReportCommandPoolExhausted(const char* name, uint32_t queueFamilyIndex, size_t capacity);
void ReportCommandPoolAbandoned(size_t count, VkResult result);

struct SubmissionSemaphores
{
    static constexpr uint32_t Capacity                 = 32;
    static constexpr uint32_t InternalReservedCapacity = 4;
    static constexpr uint32_t MaxExternalWaitCount     = Capacity - InternalReservedCapacity;

    std::array<VkSemaphore, Capacity>          semaphores{};
    std::array<uint64_t, Capacity>             values{};
    std::array<VkPipelineStageFlags, Capacity> waitStages{};
    uint32_t                                   count = 0;

    bool isEmpty() const
    {
        return count == 0;
    }

    const VkSemaphore* semaphoreData() const
    {
        return semaphores.data();
    }

    const uint64_t* valueData() const
    {
        return values.data();
    }

    const VkPipelineStageFlags* waitStageData() const
    {
        return waitStages.data();
    }

    void reset()
    {
        count = 0;
    }

    bool add(VkSemaphore semaphore, uint64_t value = 0)
    {
        if (semaphore == VK_NULL_HANDLE)
            return true;
        if (count >= Capacity)
            return false;
        semaphores[count] = semaphore;
        values[count]     = value;
        waitStages[count] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        ++count;
        return true;
    }
};

struct VulkanQueue : public VkQueueInfoFFX
{
    VkDevice device = VK_NULL_HANDLE;

    VulkanQueue()                   = default;
    VulkanQueue(const VulkanQueue&) = default;
    VulkanQueue& operator=(const VulkanQueue&) = default;

    VulkanQueue& operator=(const VkQueueInfoFFX& info)
    {
        device      = VK_NULL_HANDLE;
        queue       = info.queue;
        familyIndex = info.familyIndex;
        submitFunc  = info.submitFunc;
        return *this;
    }

    void bind(VkDevice ownerDevice, const VkQueueInfoFFX& info)
    {
        device      = ownerDevice;
        queue       = info.queue;
        familyIndex = info.familyIndex;
        submitFunc  = info.submitFunc;
    }

    void reset()
    {
        device      = VK_NULL_HANDLE;
        queue       = VK_NULL_HANDLE;
        familyIndex = 0;
        submitFunc  = nullptr;
    }

    VkResult submit(VkCommandBuffer       commandBuffer,
                    SubmissionSemaphores& semaphoresToWait,
                    SubmissionSemaphores& semaphoresToSignal,
                    VkFence               fence = VK_NULL_HANDLE);
    VkResult submit(VkCommandBuffer commandBuffer, VkSemaphore timelineSemaphore, uint64_t signalValue);
};

class VkCommands
{
    enum class State
    {
        Idle,
        Acquired,
        Submitted,
        SubmissionFailed,
    };

    VkDevice           device                  = VK_NULL_HANDLE;
    VulkanQueue        queue                   = {};
    VkCommandPool      commandPool             = VK_NULL_HANDLE;
    VkCommandBuffer    commandBuffer           = VK_NULL_HANDLE;
    VkSemaphore        semaphore               = VK_NULL_HANDLE;
    uint64_t           availableSemaphoreValue = 0;
    std::atomic<State> state{State::Idle};
    VkResult           submissionResult = VK_SUCCESS;

private:
    void release(const VkAllocationCallbacks* pAllocator = nullptr)
    {
        if (device != VK_NULL_HANDLE)
        {
            if (commandBuffer != VK_NULL_HANDLE)
                FiVulkanWrapper().vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
            if (commandPool != VK_NULL_HANDLE)
                FiVulkanWrapper().vkDestroyCommandPool(device, commandPool, pAllocator);
            if (semaphore != VK_NULL_HANDLE)
                FiVulkanWrapper().vkDestroySemaphore(device, semaphore, pAllocator);
        }

        abandon();
    }

    VkResult recordSubmission(VkResult result)
    {
        submissionResult = result;
        state.store(result == VK_SUCCESS ? State::Submitted : State::SubmissionFailed, std::memory_order_release);
        return result;
    }

public:
    ~VkCommands()
    {
        if (initiated())
            ReportCommandPoolAbandoned(1, VK_NOT_READY);
        abandon();
    }

    void abandon()
    {
        device                  = VK_NULL_HANDLE;
        commandBuffer           = VK_NULL_HANDLE;
        commandPool             = VK_NULL_HANDLE;
        semaphore               = VK_NULL_HANDLE;
        availableSemaphoreValue = 0;
        submissionResult        = VK_SUCCESS;
        queue.reset();
        state.store(State::Idle, std::memory_order_release);
    }

    VkResult releaseWhenIdle(VkDevice inputDevice, uint64_t timeoutNs)
    {
        if (device == VK_NULL_HANDLE || device != inputDevice)
            return VK_ERROR_INITIALIZATION_FAILED;

        const auto& functions = FiVulkanWrapper();
        if (!functions.vkFreeCommandBuffers || !functions.vkDestroyCommandPool || !functions.vkDestroySemaphore)
            return VK_ERROR_INITIALIZATION_FAILED;

        const State currentState = state.load(std::memory_order_acquire);
        if (currentState == State::SubmissionFailed)
            return submissionResult;
        if (currentState == State::Submitted)
        {
            if (!functions.vkGetSemaphoreCounterValue || !functions.vkWaitSemaphores || semaphore == VK_NULL_HANDLE)
                return VK_ERROR_INITIALIZATION_FAILED;

            uint64_t value  = 0;
            VkResult result = functions.vkGetSemaphoreCounterValue(device, semaphore, &value);
            if (result != VK_SUCCESS)
                return result;
            if (value < availableSemaphoreValue)
            {
                VkSemaphoreWaitInfo waitInfo = {};
                waitInfo.sType               = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
                waitInfo.semaphoreCount      = 1;
                waitInfo.pSemaphores         = &semaphore;
                waitInfo.pValues             = &availableSemaphoreValue;
                result                       = functions.vkWaitSemaphores(device, &waitInfo, timeoutNs);
                if (result != VK_SUCCESS)
                    return result;
            }
        }

        // An acquired list has no pending GPU work, even though its target value was reserved.
        release();
        return VK_SUCCESS;
    }

    bool initiated()
    {
        return commandPool != VK_NULL_HANDLE;
    }

    bool verify(VkDevice inputDevice, uint32_t queueFamily)
    {
        if (initiated() && device != inputDevice)
            return false;

        VkResult res = initiated() ? VK_SUCCESS : VK_ERROR_UNKNOWN;

        // TODO: set names

        if (res != VK_SUCCESS)
        {
            device = inputDevice;

            // command pools
            VkCommandPoolCreateInfo poolInfo = {};
            poolInfo.sType                   = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            poolInfo.pNext                   = nullptr;
            poolInfo.flags                   = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            poolInfo.queueFamilyIndex        = queueFamily;

            res = FiVulkanWrapper().vkCreateCommandPool(device, &poolInfo, nullptr, &commandPool);

            if (res == VK_SUCCESS)
            {
                // command buffers
                VkCommandBufferAllocateInfo allocInfo = {};
                allocInfo.sType                       = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
                allocInfo.level                       = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                allocInfo.commandPool                 = commandPool;
                allocInfo.commandBufferCount          = 1;

                res = FiVulkanWrapper().vkAllocateCommandBuffers(device, &allocInfo, &commandBuffer);
            }
            if (res == VK_SUCCESS)
            {
                // create timeline semaphore
                VkSemaphoreTypeCreateInfo semaphoreTypeCreateInfo = {};
                semaphoreTypeCreateInfo.sType                     = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
                semaphoreTypeCreateInfo.pNext                     = nullptr;
                semaphoreTypeCreateInfo.semaphoreType             = VK_SEMAPHORE_TYPE_TIMELINE;
                semaphoreTypeCreateInfo.initialValue              = availableSemaphoreValue;

                VkSemaphoreCreateInfo semaphoreCreateInfo = {};
                semaphoreCreateInfo.sType                 = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
                semaphoreCreateInfo.pNext                 = &semaphoreTypeCreateInfo;
                semaphoreCreateInfo.flags                 = 0;

                res = FiVulkanWrapper().vkCreateSemaphore(device, &semaphoreCreateInfo, nullptr, &semaphore);
            }
        }
        if (res != VK_SUCCESS)
        {
            release();
        }

        return res == VK_SUCCESS;
    }

    void occupy(VulkanQueue inputQueue, const char* name)
    {
        availableSemaphoreValue++;
        queue = inputQueue;
        if (queue.device == VK_NULL_HANDLE)
            queue.device = device;
        state.store(State::Acquired, std::memory_order_release);

        // TODO: set names
    }

    void unoccupy()
    {
        if (state.load(std::memory_order_acquire) == State::Acquired)
        {
            --availableSemaphoreValue;
            queue.reset();
            state.store(availableSemaphoreValue == 0 ? State::Idle : State::Submitted, std::memory_order_release);
        }
    }

    VkCommandBuffer reset()
    {
        VkResult res = FiVulkanWrapper().vkResetCommandPool(device, commandPool, 0);
        if (res == VK_SUCCESS)
        {
            res = FiVulkanWrapper().vkResetCommandBuffer(commandBuffer, 0);
            if (res == VK_SUCCESS)
            {
            }
        }

        VkCommandBufferBeginInfo beginInfo = {};
        beginInfo.sType                    = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.pNext                    = nullptr;
        beginInfo.flags                    = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        beginInfo.pInheritanceInfo         = nullptr;

        res = FiVulkanWrapper().vkBeginCommandBuffer(commandBuffer, &beginInfo);

        return commandBuffer;
    }

    VkCommandBuffer list()
    {
        return commandBuffer;
    }

    VkResult execute()
    {
        VkResult res = FiVulkanWrapper().vkEndCommandBuffer(commandBuffer);
        if (res != VK_SUCCESS)
            return res;

        return recordSubmission(queue.submit(commandBuffer, semaphore, availableSemaphoreValue));
    }

    VkResult execute(SubmissionSemaphores& semaphoresToWait, SubmissionSemaphores& semaphoresToSignal, VkFence fence = VK_NULL_HANDLE)
    {
        VkResult res = FiVulkanWrapper().vkEndCommandBuffer(commandBuffer);
        if (res != VK_SUCCESS)
            return res;

        semaphoresToSignal.add(semaphore, availableSemaphoreValue);
        return recordSubmission(queue.submit(commandBuffer, semaphoresToWait, semaphoresToSignal, fence));
    }

    VkResult drop()
    {
        VkResult res = FiVulkanWrapper().vkEndCommandBuffer(commandBuffer);
        if (res != VK_SUCCESS)
            return res;

        return recordSubmission(queue.submit(VK_NULL_HANDLE, semaphore, availableSemaphoreValue));
    }

    bool available()
    {
        const State currentState = state.load(std::memory_order_acquire);
        if (currentState == State::Idle)
            return true;
        if (currentState != State::Submitted || !FiVulkanWrapper().vkGetSemaphoreCounterValue)
            return false;

        uint64_t value = 0;
        if (FiVulkanWrapper().vkGetSemaphoreCounterValue(device, semaphore, &value) == VK_SUCCESS)
            return value >= availableSemaphoreValue;
        return false;
    }

    VkResult waitForReuse()
    {
        const State current = state.load();
        if (current == State::Idle)
            return VK_SUCCESS;
        if (current != State::Submitted)
            return submissionResult != VK_SUCCESS ? submissionResult : VK_ERROR_INITIALIZATION_FAILED;
        const VkSemaphoreWaitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &semaphore, &availableSemaphoreValue};
        return FiVulkanWrapper().vkWaitSemaphores(device, &wait, UINT64_MAX);
    }

    void releaseAfterDeviceIdle()
    {
        release();
    }
};

template <size_t NumFamilies, size_t Capacity>
class VulkanCommandPool
{
public:
private:
#ifdef FFX_PLATFORM_WINDOWS
    CRITICAL_SECTION criticalSection = {};
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
    pthread_mutex_t criticalSection = PTHREAD_MUTEX_INITIALIZER;
#endif
    uint32_t   queueFamilyIndices[NumFamilies] = {};
    VkCommands buffer[NumFamilies][Capacity]   = {};

public:
    VulkanCommandPool()
    {
#ifdef FFX_PLATFORM_WINDOWS
        InitializeCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
        pthread_mutex_init(&criticalSection, nullptr);
#endif
        for (size_t familyIndex = 0; familyIndex < NumFamilies; familyIndex++)
            queueFamilyIndices[familyIndex] = UINT32_MAX;
    }

    ~VulkanCommandPool()
    {
        size_t abandoned = 0;
        for (size_t familyIndex = 0; familyIndex < NumFamilies; familyIndex++)
        {
            for (size_t idx = 0; idx < Capacity; idx++)
            {
                auto& cmds = buffer[familyIndex][idx];
                abandoned += cmds.initiated() ? 1 : 0;
                cmds.abandon();
            }

            queueFamilyIndices[familyIndex] = UINT32_MAX;
        }
        if (abandoned)
            ReportCommandPoolAbandoned(abandoned, VK_NOT_READY);
#ifdef FFX_PLATFORM_WINDOWS
        DeleteCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
        pthread_mutex_destroy(&criticalSection);
#endif
    }

    // Call only after all users have stopped, while the owning device and dispatch are alive.
    size_t releaseAll(VkDevice device, uint64_t timeoutNs, bool deviceIdle = false)
    {
#ifdef FFX_PLATFORM_WINDOWS
        EnterCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
        pthread_mutex_lock(&criticalSection);
#endif
        const auto start     = std::chrono::steady_clock::now();
        size_t     released  = 0;
        size_t     abandoned = 0;
        VkResult   failure   = VK_SUCCESS;
        for (size_t familyIndex = 0; familyIndex < NumFamilies; ++familyIndex)
        {
            for (auto& cmds : buffer[familyIndex])
            {
                if (!cmds.initiated())
                    continue;
                if (deviceIdle)
                {
                    cmds.releaseAfterDeviceIdle();
                    ++released;
                    continue;
                }
                const auto elapsed =
                    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
                const VkResult result = cmds.releaseWhenIdle(device, elapsed < timeoutNs ? timeoutNs - elapsed : 0);
                if (result == VK_SUCCESS)
                {
                    ++released;
                }
                else
                {
                    failure = result;
                    ++abandoned;
                    cmds.abandon();
                }
            }
            queueFamilyIndices[familyIndex] = UINT32_MAX;
        }
#ifdef FFX_PLATFORM_WINDOWS
        LeaveCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
        pthread_mutex_unlock(&criticalSection);
#endif
        if (abandoned)
            ReportCommandPoolAbandoned(abandoned, failure);
        return released;
    }

    VkCommands* get(VkDevice device, VulkanQueue queue, const char* name)
    {
#ifdef FFX_PLATFORM_WINDOWS
        EnterCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
        pthread_mutex_lock(&criticalSection);
#endif

        uint32_t familyIndex = 0;
        // find family index
        for (; familyIndex < NumFamilies; familyIndex++)
        {
            if (queueFamilyIndices[familyIndex] == queue.familyIndex)
            {
                break;
            }
            else if (queueFamilyIndices[familyIndex] == UINT32_MAX)
            {
                queueFamilyIndices[familyIndex] = queue.familyIndex;
                break;
            }
        }

        if (familyIndex >= NumFamilies)
        {
            FFX_ASSERT(false);
            return nullptr;
        }

        VkCommands* pCommands = nullptr;

        for (size_t idx = 0; idx < Capacity && (pCommands == nullptr); idx++)
        {
            auto& cmds = buffer[familyIndex][idx];
            if (cmds.verify(device, queue.familyIndex) && cmds.available())
            {
                pCommands = &cmds;
            }
        }

        if (pCommands == nullptr)
        {
            // No command buffer passed both verification and availability checks.
            // Report and return rather than dereferencing a null pointer.
            ReportCommandPoolExhausted(name, queue.familyIndex, Capacity);

#ifdef FFX_PLATFORM_WINDOWS
            LeaveCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
            pthread_mutex_unlock(&criticalSection);
#endif
            return nullptr;
        }

        pCommands->occupy(queue, name);

#ifdef FFX_PLATFORM_WINDOWS
        LeaveCriticalSection(&criticalSection);
#elif FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
        pthread_mutex_unlock(&criticalSection);
#endif
        return pCommands;
    }
};

template <const int Size, typename Type = double>
struct SimpleMovingAverage
{
    Type         history[Size] = {};
    unsigned int idx           = 0;
    unsigned int updateCount   = 0;

    Type getAverage()
    {
        if (updateCount < Size)
            return 0.0;

        Type         average    = 0.f;
        unsigned int iterations = (updateCount >= Size) ? Size : updateCount;

        if (iterations > 0)
        {
            for (size_t i = 0; i < iterations; i++)
            {
                average += history[i];
            }
            average /= iterations;
        }

        return average;
    }

    Type getVariance()
    {
        if (updateCount < Size)
            return 0.0;

        Type         average    = getAverage();
        Type         variance   = 0.f;
        unsigned int iterations = (updateCount >= Size) ? Size : updateCount;

        if (iterations > 0)
        {
            for (size_t i = 0; i < iterations; i++)
            {
                variance += (history[i] - average) * (history[i] - average);
            }
            variance /= iterations;
        }

        return std::sqrt(variance);
    }

    void reset()
    {
        updateCount = 0;
        idx         = 0;
    }

    void update(Type newValue)
    {
        history[idx] = newValue;
        idx          = (idx + 1) % Size;
        updateCount++;
    }
};

bool     LoadVulkanFunctions(VkDeviceContext* vkDeviceContext);
VkResult CreateShaderModule(VkDevice device, size_t codeSize, const uint32_t* pCode, VkShaderModule* pModule, const VkAllocationCallbacks* pAllocator);
