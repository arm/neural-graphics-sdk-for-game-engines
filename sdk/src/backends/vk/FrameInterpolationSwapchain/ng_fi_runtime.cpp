/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#include "NGFiRuntime.h"
#include "FrameInterpolationSwapchainVK.h"
#include "FrameInterpolationSwapchainVK_UiComposition.h"
#include "NGLayerFrameGenerationPolicy.h"
#include "NGLayerLogging.h"
#include "NGLayerSharedState.h"
#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <algorithm>
#if defined(__ANDROID__)
#include <android/native_window.h>
#include <dlfcn.h>
#endif

#define LAYER_LOGI(...) NGLayerLog(NGLayerLogLevel::Info, __VA_ARGS__)
#define LAYER_LOGE(...) NGLayerLog(NGLayerLogLevel::Error, __VA_ARGS__)

namespace
{
    enum class SlotState : uint8_t
    {
        Free,
        Reserved,
        Active,
        Retired,
    };
    constexpr size_t        kMaxFiHandles = 64;
    NGLayerSharedState      state;
    std::mutex              mutex;
    std::condition_variable noUsers;
    uint32_t                users = 0;
    SlotState               slots[kMaxFiHandles]{};
    size_t                  nextSlot     = 0;
    VkSwapchainKHR          activeHandle = VK_NULL_HANDLE;
    std::atomic<bool>       retiring{false};
    uint64_t                generation       = 0;
    uint64_t                loggedGeneration = 0;
    bool                    loggedEnabled    = false;
    bool                    uiPremultiplied  = false;
    std::atomic<bool>       generatedTransferSrc{false};
    std::atomic<VkDevice>   registeredDevice{VK_NULL_HANDLE};
    VkDevice                fiWrapperDevice  = VK_NULL_HANDLE;
    VkDevice                failedInitDevice = VK_NULL_HANDLE;
    void                    RecordPresent();

    VkSwapchainKHR SlotHandle(size_t index)
    {
#if (VK_USE_64_BIT_PTR_DEFINES == 1)
        return reinterpret_cast<VkSwapchainKHR>(&slots[index]);
#else
        return static_cast<VkSwapchainKHR>(reinterpret_cast<uintptr_t>(&slots[index]));
#endif
    }

    template <typename Handle>
    const void* VkHandleLogPtr(Handle handle) noexcept
    {
#if (VK_USE_64_BIT_PTR_DEFINES == 1)
        return static_cast<const void*>(handle);
#else
        return reinterpret_cast<const void*>(static_cast<uintptr_t>(handle));
#endif
    }

    SlotState* FindSlotLocked(VkSwapchainKHR handle)
    {
        for (size_t i = 0; handle != VK_NULL_HANDLE && i < kMaxFiHandles; ++i)
            if (SlotHandle(i) == handle)
                return &slots[i];
        return nullptr;
    }

    bool IsRetired(VkSwapchainKHR handle)
    {
        std::lock_guard<std::mutex> lock(mutex);
        const SlotState*            slot = FindSlotLocked(handle);
        return slot && *slot == SlotState::Retired;
    }

    FrameInterpolationSwapChainVK* Active()
    {
        return state.fiSwapchain.load(std::memory_order_acquire);
    }

    void Detach()
    {
        activeHandle = VK_NULL_HANDLE;
        state.fiSwapchain.store(nullptr, std::memory_order_release);
        state.fiRecreationState.store(NGFiRecreationStateInactive, std::memory_order_release);
        state.ffxAcquireNextImage = nullptr;
        state.ffxSetHdrMetadata   = nullptr;
        state.interpolatedVkImage = VK_NULL_HANDLE;
        generatedTransferSrc.store(false, std::memory_order_release);
        state.bInterpolatedReady.store(false, std::memory_order_release);
    }

    FfxErrorCode Dispatch(const FfxFrameGenerationDispatchDescription* params, void* context)
    {
        if (!params || !context)
            return FFX_ERROR_INVALID_ARGUMENT;
        auto*          fi          = static_cast<FrameInterpolationSwapChainVK*>(context);
        const auto     command     = static_cast<VkCommandBuffer>(params->commandList);
        const auto     destination = static_cast<VkImage>(params->outputs[0].resource);
        const uint32_t width       = params->outputs[0].description.width;
        const uint32_t height      = params->outputs[0].description.height;
        // Input publication is externally serialized with present, as required
        // by the public API. Never take the lifecycle mutex from an FI callback:
        // configuration holds it while acquiring the FI object's own lock.
        const bool generated = state.bInterpolatedReady.exchange(false, std::memory_order_acq_rel) && state.interpolatedVkImage != VK_NULL_HANDLE &&
                               state.imageWidth == width && state.imageHeight == height;
        const auto source = generated ? state.interpolatedVkImage : VK_NULL_HANDLE;
        if (!command || !source || !destination || source == destination || fi->isInterpolationOutput(source) || !width || !height)
            return FFX_ERROR_INVALID_ARGUMENT;

        const bool           skipSourceTransition = generatedTransferSrc.load(std::memory_order_acquire);
        const auto           sourceState          = FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ;
        const auto           sourceLayout = skipSourceTransition ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : getVKImageLayoutFromResourceState(sourceState);
        const auto           sourceAccess = skipSourceTransition ? VK_ACCESS_MEMORY_WRITE_BIT : getVKAccessFlagsFromResourceState2(sourceState);
        VkImageMemoryBarrier barriers[2]{};
        barriers[0].sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barriers[0].srcAccessMask       = sourceAccess;
        barriers[0].dstAccessMask       = VK_ACCESS_TRANSFER_READ_BIT;
        barriers[0].oldLayout           = sourceLayout;
        barriers[0].newLayout           = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[0].image               = source;
        barriers[0].subresourceRange    = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        barriers[1]                     = barriers[0];
        barriers[1].srcAccessMask       = VK_ACCESS_SHADER_WRITE_BIT;
        barriers[1].dstAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
        barriers[1].oldLayout           = VK_IMAGE_LAYOUT_GENERAL;
        barriers[1].newLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barriers[1].image               = destination;
        FiVulkanWrapper().vkCmdPipelineBarrier(
            command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2u, barriers);
        VkImageCopy copy{};
        copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.dstSubresource = copy.srcSubresource;
        copy.extent         = {width, height, 1};
        FiVulkanWrapper().vkCmdCopyImage(command, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, destination, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        barriers[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barriers[0].dstAccessMask = sourceAccess;
        barriers[0].oldLayout     = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barriers[0].newLayout     = sourceLayout;
        barriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barriers[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        barriers[1].oldLayout     = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barriers[1].newLayout     = VK_IMAGE_LAYOUT_GENERAL;
        FiVulkanWrapper().vkCmdPipelineBarrier(command,
                                               VK_PIPELINE_STAGE_TRANSFER_BIT,
                                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                               0,
                                               0,
                                               nullptr,
                                               0,
                                               nullptr,
                                               skipSourceTransition ? 1u : 2u,
                                               skipSourceTransition ? &barriers[1] : barriers);
        // The callback context is created and retained only by this SDK runtime.
        fi->logFrameGenerationSource(FrameInterpolationSwapChainVK::FrameGenerationSource::NfruInterpolation);
        return FFX_OK;
    }

    FfxErrorCode ApplyConfig(FrameInterpolationSwapChainVK* fi, bool enabled)
    {
        if (!fi)
            return FFX_OK;
        FfxFrameGenerationConfig config{};
        config.swapChain                      = reinterpret_cast<FfxSwapchain>(fi);
        config.frameGenerationEnabled         = NGLayerShouldEnableFrameGeneration(enabled, state.vkPresentQueue != state.vkGameQueue);
        config.onlyPresentInterpolated        = state.onlyPresentInterpolated.load(std::memory_order_acquire);
        config.frameGenerationCallback        = Dispatch;
        config.frameGenerationCallbackContext = fi;
        const auto result                     = ffxSetFrameGenerationConfigToSwapchainVK(&config);
        NGLayerLog(NGLayerLogLevel::Info,
                   "[SDKFI] configure runtime=%p fi=%p generation=%llu requested=%u effective=%u onlyInterpolated=%u result=%d",
                   &state,
                   fi,
                   static_cast<unsigned long long>(generation),
                   enabled,
                   config.frameGenerationEnabled,
                   config.onlyPresentInterpolated,
                   result);
        return result;
    }

    FfxErrorCode Configure(uint32_t enabled)
    {
        if (enabled > 1)
            return FFX_ERROR_INVALID_ARGUMENT;
        std::lock_guard<std::mutex> lock(mutex);
        const bool                  requested = enabled != 0;
        if (!requested || !state.frameGenerationEnabled.load(std::memory_order_acquire))
        {
            state.interpolatedVkImage = VK_NULL_HANDLE;
            generatedTransferSrc.store(false, std::memory_order_release);
            state.bInterpolatedReady.store(false, std::memory_order_release);
        }
        const auto result = ApplyConfig(Active(), requested);
        if (result == FFX_OK)
            state.frameGenerationEnabled.store(requested, std::memory_order_release);
        return result;
    }

    void OnlyInterpolated(uint32_t enabled)
    {
        std::lock_guard<std::mutex> lock(mutex);
        state.onlyPresentInterpolated.store(enabled != 0, std::memory_order_release);
        ApplyConfig(Active(), state.frameGenerationEnabled.load(std::memory_order_acquire));
    }

    void* Acquire(VkSwapchainKHR* outHandle = nullptr)
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto*                       fi = Active();
        if (fi)
            ++users;
        if (outHandle)
            *outHandle = fi ? activeHandle : VK_NULL_HANDLE;
        return fi;
    }

    void Release()
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (--users == 0)
            noUsers.notify_all();
    }

    struct FiLease
    {
        explicit FiLease(VkDevice device)
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (state.vkDevice == device)
            {
                fi = Active();
                if (fi)
                {
                    ++users;
                    handle = activeHandle;
                    hdr    = state.ffxSetHdrMetadata;
                }
            }
        }
        ~FiLease()
        {
            if (fi)
                Release();
        }
        FiLease(const FiLease&)                = delete;
        FiLease&                       operator=(const FiLease&) = delete;
        FrameInterpolationSwapChainVK* fi                        = nullptr;
        VkSwapchainKHR                 handle                    = VK_NULL_HANDLE;
        PFN_vkSetHdrMetadataEXT        hdr                       = nullptr;
    };

    VkResult WaitDeviceIdle(VkDevice device, PFN_vkDeviceWaitIdle next)
    {
        if (!next)
            return VK_ERROR_INITIALIZATION_FAILED;
        FiLease lease(device);
        // Drain scheduled presentation before locking queues: pending GPU waits
        // can depend on submissions the presenter thread has not made yet.
        if (lease.fi)
            lease.fi->waitForPresents();
        VkQueue queues[2]{};
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (state.vkDevice == device)
            {
                queues[0] = state.vkGameQueue;
                queues[1] = state.vkPresentQueue;
            }
        }
        std::sort(std::begin(queues), std::end(queues), std::less<VkQueue>());
        const auto  end = std::unique(std::begin(queues), std::end(queues));
        std::mutex* mutexes[2]{};
        size_t      mutexCount = 0;
        for (auto queue = std::begin(queues); queue != end; ++queue)
        {
            if (*queue)
                mutexes[mutexCount++] = &GetVkQueueSubmissionMutex(*queue, device);
        }
        std::sort(mutexes, mutexes + mutexCount, std::less<std::mutex*>{});
        const auto                   mutexesEnd = std::unique(mutexes, mutexes + mutexCount);
        std::unique_lock<std::mutex> locks[2];
        for (auto* mtx = mutexes; mtx != mutexesEnd; ++mtx)
            locks[mtx - mutexes] = std::unique_lock<std::mutex>(**mtx);
        const auto result = next(device);
        if (lease.fi)
            LAYER_LOGI("[SDKFI] device idle runtime=%p device=%p fi=%p result=%d", &state, device, lease.fi, result);
        return result;
    }

    void* Retire(VkSwapchainKHR handle, bool* wasRetired = nullptr)
    {
        std::unique_lock<std::mutex> lock(mutex);
        SlotState*                   slot = FindSlotLocked(handle);
        if (wasRetired)
            *wasRetired = slot && *slot == SlotState::Retired;
        auto* fi = Active();
        if (!fi || !slot || *slot != SlotState::Active || handle != activeHandle)
            return nullptr;
        retiring.store(true, std::memory_order_release);
        *slot = SlotState::Retired;
        Detach();
        noUsers.wait(lock, [] { return users == 0; });
        return fi;
    }

    int ReserveSlot()
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (size_t offset = 0; offset < kMaxFiHandles; ++offset)
        {
            const size_t candidate = (nextSlot + offset) % kMaxFiHandles;
            if (slots[candidate] == SlotState::Free)
            {
                slots[candidate] = SlotState::Reserved;
                nextSlot         = (candidate + 1) % kMaxFiHandles;
                return static_cast<int>(candidate);
            }
        }
        return -1;
    }

    void ReleaseSlot(int slotIndex)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (slotIndex >= 0 && slots[slotIndex] == SlotState::Reserved)
            slots[slotIndex] = SlotState::Free;
    }

    VkSwapchainKHR Publish(int slotIndex, void* handle, PFN_vkAcquireNextImageKHR acquire, PFN_vkSetHdrMetadataEXT hdr)
    {
        std::lock_guard<std::mutex> lock(mutex);
        slots[slotIndex]          = SlotState::Active;
        activeHandle              = SlotHandle(static_cast<size_t>(slotIndex));
        state.ffxAcquireNextImage = acquire;
        state.ffxSetHdrMetadata   = hdr;
        state.fiRecreationState.store(NGFiRecreationStateActive, std::memory_order_release);
        state.fiSwapchain.store(static_cast<FrameInterpolationSwapChainVK*>(handle), std::memory_order_release);
        if (++generation == 0)
            generation = 1;
        NGLayerLog(NGLayerLogLevel::Info, "[SDKFI] publish runtime=%p fi=%p generation=%llu", &state, handle, static_cast<unsigned long long>(generation));
        return activeHandle;
    }

    uint32_t ConsumeRetired(VkSwapchainKHR handle)
    {
        std::lock_guard<std::mutex> lock(mutex);
        SlotState*                  slot = FindSlotLocked(handle);
        if (!slot || *slot != SlotState::Retired)
            return 0;
        *slot = SlotState::Free;
        return 1;
    }

    FfxErrorCode Replace(VkQueue queue, VkSwapchainKHR* handle, const VkSwapchainCreateInfoKHR* info, const VkFrameInterpolationInfoFFX* fiInfo)
    {
        FfxSwapchain swapchain = reinterpret_cast<FfxSwapchain>(*handle);
        auto         result    = ffxReplaceSwapchainForFrameinterpolationVK(reinterpret_cast<FfxCommandQueue>(queue), swapchain, info, fiInfo);
        if (result != FFX_OK)
            return result;
        // The replacement API returned a new SDK-owned FI object.
        auto* fi = reinterpret_cast<FrameInterpolationSwapChainVK*>(swapchain);
        fi->useNativeSwapchainLayout();
        fi->useExternalGeneratedOutput();
        fi->setPhysicalPresentCallback(RecordPresent);
        {
            std::lock_guard<std::mutex> lock(mutex);
            result = ApplyConfig(fi, state.frameGenerationEnabled.load(std::memory_order_acquire));
        }
        if (result != FFX_OK)
        {
            vkDestroySwapchainFFX(fiInfo->device, reinterpret_cast<VkSwapchainKHR>(fi), fiInfo->pAllocator);
            return result;
        }
        *handle = reinterpret_cast<VkSwapchainKHR>(fi);
        return FFX_OK;
    }

    VkResult Present(void* handle, VkQueue queue, const VkPresentInfoKHR* info, uint64_t frame)
    {
        // QueuePresent retains the SDK operation lease for this call.
        auto*       fi = static_cast<FrameInterpolationSwapChainVK*>(handle);
        FfxResource ui{};
        uint32_t    flags = FFX_UI_COMPOSITION_FLAG_ENABLE_INTERNAL_UI_DOUBLE_BUFFERING;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (state.realFrameHasUi.load(std::memory_order_acquire))
                flags |= FFX_UI_COMPOSITION_FLAG_REAL_FRAME_HAS_UI;
            if (state.uiTextureVkImage && state.imageWidth && state.imageHeight)
            {
                if (uiPremultiplied)
                    flags |= FFX_UI_COMPOSITION_FLAG_USE_PREMUL_ALPHA;
                FfxResourceDescription description{};
                description.type     = FFX_RESOURCE_TYPE_TEXTURE2D;
                description.format   = ffxGetSurfaceFormatVK(state.imageFormat);
                description.width    = state.imageWidth;
                description.height   = state.imageHeight;
                description.depth    = 1;
                description.mipCount = 1;
                ui                   = ffxGetResourceVK(state.uiTextureVkImage, description, nullptr, FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ);
            }
            const bool enabled = state.frameGenerationEnabled.load(std::memory_order_acquire);
            if (loggedGeneration != generation || loggedEnabled != enabled)
            {
                NGLayerLog(NGLayerLogLevel::Info,
                           "[SDKFI] present runtime=%p fi=%p generation=%llu frame=%llu requested=%u ui=%u realFrameHasUi=%u",
                           &state,
                           handle,
                           static_cast<unsigned long long>(generation),
                           static_cast<unsigned long long>(frame),
                           enabled,
                           ui.resource != nullptr,
                           state.realFrameHasUi.load(std::memory_order_acquire));
                loggedGeneration = generation;
                loggedEnabled    = enabled;
            }
        }
        fi->registerUiResource(ui, flags);
        fi->setNextFrameID(frame);
        const VkResult result = fi->queuePresent(queue, info);
        generatedTransferSrc.store(false, std::memory_order_release);
        state.bInterpolatedReady.store(false, std::memory_order_release);
        return result;
    }

    FfxErrorCode DirectOutput(uint32_t width, uint32_t height, FfxResource* output)
    {
        if (!output)
            return FFX_ERROR_INVALID_ARGUMENT;
        *output = {};
        std::lock_guard<std::mutex> lock(mutex);
        auto*                       fi = Active();
        return fi ? fi->getDirectInterpolationOutput(width, height, output) : FFX_ERROR_INVALID_ARGUMENT;
    }

    FfxErrorCode Input(const NGFiLayerInput* request)
    {
        if (!request)
            return FFX_ERROR_INVALID_ARGUMENT;
        std::lock_guard<std::mutex> lock(mutex);
        const bool                  generated = (request->flags & NGFiInputGenerated) && request->generatedImage;
        const bool                  ui        = (request->flags & NGFiInputUi) && request->uiImage;
        if (ui && !NGFiIsSupportedUiFormat(request->uiFormat))
            return FFX_ERROR_INVALID_ARGUMENT;
        if (generated || ui)
        {
            auto* fi = Active();
            if (!fi || !request->width || !request->height)
                return FFX_ERROR_INVALID_ARGUMENT;
            const FfxResource output = fi->interpolationOutput();
            if (!output.resource || request->width != output.description.width || request->height != output.description.height)
                return FFX_ERROR_INVALID_ARGUMENT;
        }
        if (request->flags & NGFiInputRealFrameUi)
            state.realFrameHasUi.store(request->realFrameHasUi != 0, std::memory_order_release);
        if (request->flags & NGFiInputUi)
        {
            state.uiTextureVkImage = request->uiImage;
            uiPremultiplied        = ui && (request->flags & NGFiInputUiPremul);
            if (ui)
                state.imageFormat = request->uiFormat;
        }
        if (generated || ui)
        {
            state.imageWidth  = request->width;
            state.imageHeight = request->height;
        }
        if (request->flags & NGFiInputGenerated)
        {
            state.interpolatedVkImage = request->generatedImage;
            generatedTransferSrc.store(generated && (request->flags & NGFiInputGeneratedTransferSrc), std::memory_order_release);
            state.bInterpolatedReady.store(generated, std::memory_order_release);
        }
        return FFX_OK;
    }

    void RecordPresent()
    {
        state.physicalPresentCount.fetch_add(1, std::memory_order_relaxed);
        state.lastPhysicalPresentNs.store(
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()),
            std::memory_order_release);
    }

    void EndRetire()
    {
        retiring.store(false, std::memory_order_release);
    }

    constexpr uint64_t kRetireAcquireTimeoutNs = 500ull * 1000ull * 1000ull;

    VkResult CreateSwapchain(VkDevice                        device,
                             const VkSwapchainCreateInfoKHR* pCreateInfo,
                             const VkAllocationCallbacks*    pAllocator,
                             VkSwapchainKHR*                 pSwapchain,
                             const NGFiSwapchainCreate*      dispatch)
    {
        LAYER_LOGI("CreateSwapchainKHR: entry device=%p extent=%ux%u",
                   static_cast<const void*>(device),
                   pCreateInfo ? pCreateInfo->imageExtent.width : 0,
                   pCreateInfo ? pCreateInfo->imageExtent.height : 0);

        if (!dispatch || !dispatch->create || !pCreateInfo || !pSwapchain)
            return VK_ERROR_INITIALIZATION_FAILED;
        if (dispatch->queues.vkDevice && dispatch->queues.vkDevice != device)
            return dispatch->create(device, pCreateInfo, pAllocator, pSwapchain);
        auto createSwapchainKHR = dispatch->create;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if ((fiWrapperDevice != VK_NULL_HANDLE && fiWrapperDevice == device) ||
                (fiWrapperDevice == VK_NULL_HANDLE && (state.vkDevice == VK_NULL_HANDLE || state.vkDevice == device)))
            {
                const auto& queues         = dispatch->queues;
                state.vkDevice             = queues.vkDevice;
                state.vkPhysicalDevice     = queues.vkPhysicalDevice;
                state.vkGameQueue          = queues.vkGameQueue;
                state.vkGameQueueFamily    = queues.vkGameQueueFamily;
                state.vkPresentQueue       = queues.vkPresentQueue;
                state.vkPresentQueueFamily = queues.vkPresentQueueFamily;
                registeredDevice.store(device, std::memory_order_release);
            }
        }
        // Re-entry guard: ffxReplaceSwapchainForFrameinterpolationVK internally calls
        // vkCreateSwapchainKHR to create its own presentation swapchain. Without this guard
        // the re-entrant call would trigger FI initialization recursively.
        static thread_local bool s_inFfxInit = false;

        // Applications see an FI pointer-cast as their VkSwapchainKHR handle. It cannot
        // be passed to the driver as oldSwapchain, nor can FI's internal real swapchain:
        // the FI object owns and tears down that native swapchain. Retire FI first,
        // then create the replacement native swapchain with no oldSwapchain.
        bool                           oldWasRetired = false;
        FrameInterpolationSwapChainVK* fiToRetire =
            (!s_inFfxInit && pCreateInfo) ? static_cast<FrameInterpolationSwapChainVK*>(Retire(pCreateInfo->oldSwapchain, &oldWasRetired)) : nullptr;

        if (fiToRetire)
        {
            LAYER_LOGI("CreateSwapchainKHR: retiring FI swapchain %p before resize", VkHandleLogPtr(pCreateInfo->oldSwapchain));
            // FI teardown drains scheduled presentation before its synchronized
            // queue/device idle waits; a raw device-idle call here races its worker.
            vkDestroySwapchainFFX(device, reinterpret_cast<VkSwapchainKHR>(fiToRetire), pAllocator);
            EndRetire();
            LAYER_LOGI("CreateSwapchainKHR: retired FI swapchain destroy complete");
        }

        VkSwapchainCreateInfoKHR        sanitizedCreateInfo{};
        const VkSwapchainCreateInfoKHR* driverCreateInfo = pCreateInfo;
        if (fiToRetire || oldWasRetired)
        {
            sanitizedCreateInfo              = *pCreateInfo;
            sanitizedCreateInfo.oldSwapchain = VK_NULL_HANDLE;
            driverCreateInfo                 = &sanitizedCreateInfo;
        }
        VkResult result = createSwapchainKHR(device, driverCreateInfo, pAllocator, pSwapchain);

        if (result == VK_SUCCESS && pSwapchain && *pSwapchain != VK_NULL_HANDLE && pCreateInfo)
        {
            // Store application swapchain parameters only on the outer (non-re-entrant) call.
            if (!s_inFfxInit)
            {
                bool skipFiForSecondarySwapchain = false;
                bool hasFiWrapper                = false;
                {
                    std::lock_guard<std::mutex>    fiLock(mutex);
                    FrameInterpolationSwapChainVK* activeFi = state.fiSwapchain.load(std::memory_order_acquire);
                    skipFiForSecondarySwapchain             = activeFi != nullptr;
                    hasFiWrapper                            = (fiWrapperDevice != VK_NULL_HANDLE && fiWrapperDevice == device);
                }
                if (skipFiForSecondarySwapchain)
                {
                    LAYER_LOGI("CreateSwapchainKHR: secondary swapchain while FI active; using passthrough");
                    return result;
                }

                if (!hasFiWrapper || state.fiRecreationState.load(std::memory_order_acquire) < NGFiRecreationStateInactive)
                {
                    LAYER_LOGE("CreateSwapchainKHR: FI disabled due to InitVulkanWrapper failure/skip; passthrough swapchain will be used");
                    return result;
                }

                state.vkSwapchain             = *pSwapchain;
                state.vkSurface               = pCreateInfo->surface;
                state.vkSwapchainFormat       = pCreateInfo->imageFormat;
                state.vkSwapchainWidth        = pCreateInfo->imageExtent.width;
                state.vkSwapchainHeight       = pCreateInfo->imageExtent.height;
                state.vkSwapchainMinImages    = pCreateInfo->minImageCount;
                state.vkSwapchainPreTransform = pCreateInfo->preTransform;
                LAYER_LOGI("CreateSwapchainKHR: stored vkSwapchain=%p surface=%p fmt=%d %ux%u preTransform=%d",
                           VkHandleLogPtr(*pSwapchain),
                           VkHandleLogPtr(pCreateInfo->surface),
                           static_cast<int>(pCreateInfo->imageFormat),
                           pCreateInfo->imageExtent.width,
                           pCreateInfo->imageExtent.height,
                           static_cast<int>(pCreateInfo->preTransform));

                // Initialize FI before returning its handle so the application queries
                // replacement images when creating backbuffer views.
                VkDevice         vkDev = state.vkDevice;
                VkPhysicalDevice vkPd  = state.vkPhysicalDevice;
                VkQueue          vkQ   = state.vkGameQueue;
                uint32_t         qFam  = state.vkGameQueueFamily;
                // Prefer the captured present queue, falling back to the game queue.
                // A distinct queue avoids sharing a submission stream with application rendering.
                VkQueue  vkPQ  = (state.vkPresentQueue != VK_NULL_HANDLE) ? state.vkPresentQueue : vkQ;
                uint32_t pQFam = (state.vkPresentQueue != VK_NULL_HANDLE) ? state.vkPresentQueueFamily : qFam;
                LAYER_LOGI("CreateSwapchainKHR: gameQ=%p presentQ=%p %s",
                           static_cast<const void*>(vkQ),
                           static_cast<const void*>(vkPQ),
                           (vkPQ != vkQ) ? "(separate)" : "(same - no extra queue injected)");

                if (vkDev != VK_NULL_HANDLE && vkPd != VK_NULL_HANDLE && vkQ != VK_NULL_HANDLE)
                {
                    // Clear the caller's oldSwapchain; the replacement API sets it to
                    // the native swapchain being replaced before creating its real swapchain.
                    VkSwapchainCreateInfoKHR scCI = *pCreateInfo;
                    scCI.oldSwapchain             = VK_NULL_HANDLE;
                    if (scCI.minImageCount == 0 || scCI.minImageCount > FFX_FRAME_INTERPOLATION_SWAP_CHAIN_MAX_BUFFER_COUNT)
                    {
                        LAYER_LOGE("CreateSwapchainKHR: requested minImageCount %u outside supported FI range [1, %u]; disabling FI",
                                   scCI.minImageCount,
                                   FFX_FRAME_INTERPOLATION_SWAP_CHAIN_MAX_BUFFER_COUNT);
                        return result;
                    }

                    constexpr VkImageUsageFlags requiredSwapchainUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
                    VkSurfaceCapabilitiesKHR    surfaceCaps{};
                    if (!dispatch->surfaceCapabilities)
                    {
                        LAYER_LOGE("CreateSwapchainKHR: surfaceCapabilities callback unavailable; disabling FI");
                        return result;
                    }
                    const VkResult capsResult = dispatch->surfaceCapabilities(vkPd, pCreateInfo->surface, &surfaceCaps);
                    if (capsResult != VK_SUCCESS || (surfaceCaps.supportedUsageFlags & requiredSwapchainUsage) != requiredSwapchainUsage)
                    {
                        LAYER_LOGE("CreateSwapchainKHR: surface missing required FI usage flags (result=%d supported=0x%x required=0x%x); using passthrough",
                                   static_cast<int>(capsResult),
                                   surfaceCaps.supportedUsageFlags,
                                   requiredSwapchainUsage);
                        return result;
                    }

                    const int slotIndex = ReserveSlot();
                    if (slotIndex < 0)
                    {
                        LAYER_LOGE("CreateSwapchainKHR: retired FI handle table full; using passthrough");
                        return result;
                    }

                    VkFrameInterpolationInfoFFX fiInfo{};
                    fiInfo.physicalDevice    = vkPd;
                    fiInfo.device            = vkDev;
                    fiInfo.gameQueue         = {vkQ, qFam, nullptr};
                    fiInfo.asyncComputeQueue = {vkQ, qFam, nullptr};
                    fiInfo.presentQueue      = {vkPQ, pQFam, nullptr};
                    fiInfo.imageAcquireQueue = {vkPQ, pQFam, nullptr};
                    fiInfo.compositionMode   = VK_COMPOSITION_MODE_NOT_FORCED_FFX;
                    fiInfo.pAllocator        = pAllocator;

                    VkSwapchainKHR ffxSc = *pSwapchain;
                    s_inFfxInit          = true;
                    FfxErrorCode rc      = Replace(vkQ, &ffxSc, &scCI, &fiInfo);
                    s_inFfxInit          = false;

                    if (rc == FFX_OK)
                    {
                        FrameInterpolationSwapChainVK* fi                = reinterpret_cast<FrameInterpolationSwapChainVK*>(ffxSc);
                        bool                           fiReadyForPublish = true;

                        FfxSwapchainReplacementFunctions repFuncs{};
                        PFN_vkAcquireNextImageKHR        acquireNextImage = nullptr;
                        PFN_vkSetHdrMetadataEXT          setHdrMetadata   = nullptr;
                        const FfxErrorCode               replacementFnsRc = ffxGetSwapchainReplacementFunctionsVK(static_cast<FfxDevice>(vkDev), &repFuncs);
                        if (replacementFnsRc == FFX_OK)
                        {
                            acquireNextImage = repFuncs.acquireNextImageKHR;
                            setHdrMetadata   = repFuncs.setHdrMetadataEXT;
                        }
                        if (!acquireNextImage)
                        {
                            LAYER_LOGE("[NGLayerVerify][LAY02FixV1] CreateSwapchainKHR: replacement acquire function unavailable rc=%d",
                                       static_cast<int>(replacementFnsRc));
                            vkDestroySwapchainFFX(vkDev, reinterpret_cast<VkSwapchainKHR>(fi), pAllocator);
                            ReleaseSlot(slotIndex);
                            *pSwapchain       = VK_NULL_HANDLE;
                            result            = VK_ERROR_INITIALIZATION_FAILED;
                            fiReadyForPublish = false;
                        }

                        if (fiReadyForPublish)
                        {
                            const bool effectiveEnabled =
                                NGLayerShouldEnableFrameGeneration(state.frameGenerationEnabled.load(std::memory_order_acquire), vkPQ != vkQ);
                            LAYER_LOGI("CreateSwapchainKHR: FG %s (presentQ %s game queue) UI composition=automatic",
                                       effectiveEnabled ? "enabled" : "disabled (passthrough - same queue)",
                                       (vkPQ != vkQ) ? "separate from" : "same as");

#if defined(__ANDROID__)
                            // Request a 120 Hz preference; the platform may ignore or adjust it.
                            // Resolve dynamically for compatibility with systems lacking this API.
                            LAYER_LOGI("CreateSwapchainKHR: fgEnabled=%d nativeWin=%p", static_cast<int>(effectiveEnabled), dispatch->nativeWindow);
                            if (effectiveEnabled && static_cast<ANativeWindow*>(dispatch->nativeWindow))
                            {
                                using PFN_setFR = int32_t (*)(ANativeWindow*, float, int8_t);
                                // ANativeWindow_setFrameRate is in libnativewindow.so, not RTLD_DEFAULT
                                void*   libnw           = dlopen("libnativewindow.so", RTLD_NOLOAD | RTLD_GLOBAL);
                                void*   rawSetFrameRate = libnw ? dlsym(libnw, "ANativeWindow_setFrameRate") : nullptr;
                                auto    pfnSetFrameRate = reinterpret_cast<PFN_setFR>(rawSetFrameRate);
                                int32_t r = pfnSetFrameRate ? pfnSetFrameRate(static_cast<ANativeWindow*>(dispatch->nativeWindow), 120.0f, 0) : -1;
                                if (libnw)
                                    dlclose(libnw);
                                LAYER_LOGI("CreateSwapchainKHR: ANativeWindow_setFrameRate(120Hz) = %d (pfn=%p)", r, rawSetFrameRate);
                            }
#endif

                            *pSwapchain = Publish(slotIndex, fi, acquireNextImage, setHdrMetadata);

                            LAYER_LOGI("CreateSwapchainKHR: FI swapchain -> %p (state=1) - NFRU can now check fiSwapchain.load()",
                                       static_cast<const void*>(fi));
                        }
                    }
                    else
                    {
                        ReleaseSlot(slotIndex);
                        LAYER_LOGE("CreateSwapchainKHR: ffxReplaceSwapchain failed rc=%d", static_cast<int>(rc));
                        *pSwapchain = VK_NULL_HANDLE;
                        result      = VK_ERROR_INITIALIZATION_FAILED;
                    }
                }
                else
                {
                    LAYER_LOGI("CreateSwapchainKHR: device/queue not ready (dev=%p pd=%p q=%p) - passthrough",
                               static_cast<const void*>(vkDev),
                               static_cast<const void*>(vkPd),
                               static_cast<const void*>(vkQ));
                }
            }  // !s_inFfxInit
        }
        return result;
    }

    void FillPresentResults(const VkPresentInfoKHR* pPresentInfo, VkResult result)
    {
        if (pPresentInfo && pPresentInfo->pResults)
        {
            for (uint32_t i = 0; i < pPresentInfo->swapchainCount; ++i)
                pPresentInfo->pResults[i] = result;
        }
    }

    VkResult DrainPresentSyncOnQueue(VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
    {
        if (!pPresentInfo)
            return VK_SUCCESS;

        const VkSwapchainPresentFenceInfoEXT* fenceInfo = nullptr;
        const auto*                           slow      = static_cast<const VkBaseInStructure*>(pPresentInfo->pNext);
        const auto*                           fast      = slow;
        while (slow != nullptr)
        {
            if (slow->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT && !fenceInfo)
            {
                // Vulkan pNext chain dispatch requires reinterpret_cast after validating sType.
                fenceInfo = reinterpret_cast<const VkSwapchainPresentFenceInfoEXT*>(slow);
            }
            slow = slow->pNext;
            if (fast != nullptr && fast->pNext != nullptr)
            {
                fast = fast->pNext->pNext;
                if (slow != nullptr && slow == fast)
                    break;
            }
            else
            {
                fast = nullptr;
            }
        }

        const uint32_t fenceCount = (fenceInfo && fenceInfo->pFences) ? (std::min)(fenceInfo->swapchainCount, pPresentInfo->swapchainCount) : 0u;
        VkFence        firstFence = VK_NULL_HANDLE;
        uint32_t       firstIdx   = fenceCount;
        for (uint32_t idx = 0; idx < fenceCount; ++idx)
        {
            if (fenceInfo->pFences[idx] != VK_NULL_HANDLE)
            {
                firstFence = fenceInfo->pFences[idx];
                firstIdx   = idx;
                break;
            }
        }

        if (pPresentInfo->waitSemaphoreCount == 0 && firstFence == VK_NULL_HANDLE)
            return VK_SUCCESS;
        if (queue == VK_NULL_HANDLE || !FiVulkanWrapper().vkQueueSubmit)
            return VK_ERROR_DEVICE_LOST;

        std::lock_guard<std::mutex>                          queueLock(GetVkQueueSubmissionMutex(queue, registeredDevice.load(std::memory_order_acquire)));
        constexpr uint32_t                                   kMaxWaitStageBatch = 32;
        std::array<VkPipelineStageFlags, kMaxWaitStageBatch> waitStages{};
        waitStages.fill(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);

        if (pPresentInfo->waitSemaphoreCount > 0)
        {
            for (uint32_t offset = 0; offset < pPresentInfo->waitSemaphoreCount; offset += kMaxWaitStageBatch)
            {
                const uint32_t batchCount  = (std::min)(kMaxWaitStageBatch, pPresentInfo->waitSemaphoreCount - offset);
                const bool     isLastBatch = (offset + batchCount == pPresentInfo->waitSemaphoreCount);
                VkSubmitInfo   submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                submitInfo.waitSemaphoreCount = batchCount;
                submitInfo.pWaitSemaphores    = pPresentInfo->pWaitSemaphores + offset;
                submitInfo.pWaitDstStageMask  = waitStages.data();
                const VkResult submitRes      = FiVulkanWrapper().vkQueueSubmit(queue, 1u, &submitInfo, isLastBatch ? firstFence : VK_NULL_HANDLE);
                if (submitRes != VK_SUCCESS)
                    return submitRes;
            }
        }
        else
        {
            const VkResult submitRes = FiVulkanWrapper().vkQueueSubmit(queue, 0u, nullptr, firstFence);
            if (submitRes != VK_SUCCESS)
                return submitRes;
        }

        for (uint32_t idx = firstIdx + 1; idx < fenceCount; ++idx)
        {
            const VkFence extraFence = fenceInfo->pFences[idx];
            if (extraFence == VK_NULL_HANDLE)
                continue;
            bool duplicate = false;
            for (uint32_t prev = firstIdx; prev < idx; ++prev)
            {
                if (fenceInfo->pFences[prev] == extraFence)
                {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate)
            {
                const VkResult submitRes = FiVulkanWrapper().vkQueueSubmit(queue, 0u, nullptr, extraFence);
                if (submitRes != VK_SUCCESS)
                    return submitRes;
            }
        }
        return VK_SUCCESS;
    }

    VkResult QueuePresent(VkQueue queue, const VkPresentInfoKHR* pPresentInfo, PFN_vkQueuePresentKHR fn)
    {
        if (!pPresentInfo || (pPresentInfo->swapchainCount && !pPresentInfo->pSwapchains) ||
            (pPresentInfo->waitSemaphoreCount && !pPresentInfo->pWaitSemaphores))
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        // Re-entry guard prevents recursion when FI's queuePresent calls back into the layer.
        static thread_local bool s_inFiPresent = false;

        static std::atomic<uint32_t> s_cnt{0};
        enum class PresentRoute
        {
            Unknown,
            Passthrough,
            FrameInterpolation,
        };
        static std::atomic<PresentRoute> s_loggedPresentRoute{PresentRoute::Unknown};

        if (pPresentInfo->swapchainCount > 0 && !s_inFiPresent)
        {
            VkSwapchainKHR                 activeFiHandle   = VK_NULL_HANDLE;
            FrameInterpolationSwapChainVK* fi               = static_cast<FrameInterpolationSwapChainVK*>(Acquire(&activeFiHandle));
            bool                           containsActiveFi = false;
            for (uint32_t i = 0; fi && i < pPresentInfo->swapchainCount; ++i)
            {
                if (pPresentInfo->pSwapchains[i] == activeFiHandle)
                {
                    containsActiveFi = true;
                    break;
                }
            }
            if (fi && !containsActiveFi)
            {
                Release();
                fi = nullptr;
            }
            else if (fi && pPresentInfo->swapchainCount != 1)
            {
                Release();
                LAYER_LOGE("QueuePresentKHR: multi-swapchain presents containing the FI handle are unsupported");
                const VkResult drainRes = DrainPresentSyncOnQueue(queue, pPresentInfo);
                const VkResult err      = drainRes != VK_SUCCESS ? drainRes : VK_ERROR_SURFACE_LOST_KHR;
                FillPresentResults(pPresentInfo, err);
                return err;
            }
            if (!fi)
            {
                for (uint32_t i = 0; i < pPresentInfo->swapchainCount; ++i)
                {
                    if (IsRetired(pPresentInfo->pSwapchains[i]))
                    {
                        const VkResult targetRes = pPresentInfo->swapchainCount != 1 ? VK_ERROR_SURFACE_LOST_KHR : VK_ERROR_OUT_OF_DATE_KHR;
                        const VkResult drainRes  = DrainPresentSyncOnQueue(queue, pPresentInfo);
                        const VkResult err       = drainRes != VK_SUCCESS ? drainRes : targetRes;
                        FillPresentResults(pPresentInfo, err);
                        return err;
                    }
                }

                if (activeFiHandle == VK_NULL_HANDLE &&
                    s_loggedPresentRoute.exchange(PresentRoute::Passthrough, std::memory_order_relaxed) != PresentRoute::Passthrough)
                {
                    LAYER_LOGI("QueuePresentKHR: FI unavailable; using passthrough");
                }
            }
            else
            {
                if (s_loggedPresentRoute.exchange(PresentRoute::FrameInterpolation, std::memory_order_relaxed) != PresentRoute::FrameInterpolation)
                {
                    LAYER_LOGI("QueuePresentKHR: FI swapchain present route active");
                }
                const uint32_t frameCount = s_cnt.fetch_add(1, std::memory_order_relaxed) + 1;

                VkSwapchainKHR   fiHandle    = reinterpret_cast<VkSwapchainKHR>(fi);
                VkPresentInfoKHR patchedInfo = *pPresentInfo;
                patchedInfo.pSwapchains      = &fiHandle;
                patchedInfo.swapchainCount   = 1;

                s_inFiPresent = true;
                VkResult res  = Present(fi, queue, &patchedInfo, frameCount);
                s_inFiPresent = false;
                Release();
                if (pPresentInfo->pResults)
                    pPresentInfo->pResults[0] = res;

                // Engine-agnostic policy: propagate FI present errors to the caller.
                // The layer must not mask non-success VkResult values as success.
                if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR)
                {
                    LAYER_LOGE("[NGLayerVerify][LAY02FixV1] QueuePresentKHR: propagating FI present error %d", static_cast<int>(res));
                }
                return res;
            }
        }
        VkResult result = VK_ERROR_DEVICE_LOST;
        if (fn)
        {
            std::lock_guard<std::mutex> queueLock(GetVkQueueSubmissionMutex(queue, registeredDevice.load(std::memory_order_acquire)));
            result = fn(queue, pPresentInfo);
        }
        if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR)
            RecordPresent();
        return result;
    }

    void DestroySwapchain(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator, PFN_vkDestroySwapchainKHR destroySwapchainKHR)
    {
        bool skipRetiredOriginal = false;
        if (ConsumeRetired(swapchain))
        {
            LAYER_LOGI("DestroySwapchainKHR: skipping retired FI handle %p", VkHandleLogPtr(swapchain));
            return;
        }
        if (auto* fi = Retire(swapchain))
        {
            LAYER_LOGI("DestroySwapchainKHR: destroying FI swapchain %p", VkHandleLogPtr(swapchain));
            vkDestroySwapchainFFX(device, reinterpret_cast<VkSwapchainKHR>(fi), pAllocator);
            ConsumeRetired(swapchain);
            EndRetire();
            return;
        }
        {
            std::lock_guard<std::mutex>    fiLock(mutex);
            FrameInterpolationSwapChainVK* fi             = state.fiSwapchain.load(std::memory_order_acquire);
            VkSwapchainKHR                 originalHandle = state.vkSwapchain;
            if (fi && swapchain == originalHandle)
            {
                skipRetiredOriginal = true;
            }
        }

        if (skipRetiredOriginal)
        {
            // The FI object owns the retired original swapchain.
            LAYER_LOGI("DestroySwapchainKHR: skipping %p (original, already retired by FFX)", VkHandleLogPtr(swapchain));
            return;
        }
        if (destroySwapchainKHR)
            destroySwapchainKHR(device, swapchain, pAllocator);
    }

    VkResult AcquireNextImage(
        VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* pImageIndex, PFN_vkAcquireNextImageKHR fn)
    {
        FiLease lease(device);
        if (lease.fi && swapchain == lease.handle)
        {
            if (retiring.load(std::memory_order_acquire) && timeout == UINT64_MAX)
                timeout = kRetireAcquireTimeoutNs;
            return lease.fi->acquireNextImage(device, reinterpret_cast<VkSwapchainKHR>(lease.fi), timeout, semaphore, fence, pImageIndex);
        }
        if (IsRetired(swapchain))
            return VK_ERROR_OUT_OF_DATE_KHR;
        return fn ? fn(device, swapchain, timeout, semaphore, fence, pImageIndex) : VK_ERROR_DEVICE_LOST;
    }

    VkResult AcquireNextImage2(VkDevice device, const VkAcquireNextImageInfoKHR* pAcquireInfo, uint32_t* pImageIndex, PFN_vkAcquireNextImage2KHR fn)
    {
        if (!pAcquireInfo)
            return VK_ERROR_INITIALIZATION_FAILED;

        FiLease  lease(device);
        uint64_t timeout = pAcquireInfo->timeout;
        if (lease.fi && pAcquireInfo->swapchain == lease.handle)
        {
            if (retiring.load(std::memory_order_acquire) && timeout == UINT64_MAX)
                timeout = kRetireAcquireTimeoutNs;
            return lease.fi->acquireNextImage(
                device, reinterpret_cast<VkSwapchainKHR>(lease.fi), timeout, pAcquireInfo->semaphore, pAcquireInfo->fence, pImageIndex);
        }
        if (IsRetired(pAcquireInfo->swapchain))
            return VK_ERROR_OUT_OF_DATE_KHR;
        return fn ? fn(device, pAcquireInfo, pImageIndex) : VK_ERROR_DEVICE_LOST;
    }

    VkResult GetImages(VkDevice device, VkSwapchainKHR swapchain, uint32_t* pSwapchainImageCount, VkImage* pSwapchainImages, PFN_vkGetSwapchainImagesKHR fn)
    {
        FiLease lease(device);
        if (lease.fi && swapchain == lease.handle)
        {
            return lease.fi->getSwapchainImages(device, pSwapchainImageCount, pSwapchainImages);
        }
        if (IsRetired(swapchain))
        {
            if (pSwapchainImageCount)
                *pSwapchainImageCount = 0;
            return VK_ERROR_OUT_OF_DATE_KHR;
        }
        return fn ? fn(device, swapchain, pSwapchainImageCount, pSwapchainImages) : VK_ERROR_DEVICE_LOST;
    }

    void SetHdrMetadata(
        VkDevice device, uint32_t swapchainCount, const VkSwapchainKHR* pSwapchains, const VkHdrMetadataEXT* pMetadata, PFN_vkSetHdrMetadataEXT passthroughFn)
    {
        FiLease                        lease(device);
        FrameInterpolationSwapChainVK* fi       = lease.fi;
        const VkSwapchainKHR           fiHandle = lease.handle;

        if (pSwapchains && pMetadata && swapchainCount > 0)
        {
            for (uint32_t i = 0; i < swapchainCount; ++i)
            {
                if (fi && pSwapchains[i] == fiHandle)
                {
                    if (lease.hdr)
                        fi->setHdrMetadata(device, &pMetadata[i]);
                    else
                        LAYER_LOGE("SetHdrMetadataEXT: FI metadata extension is unavailable");
                }
                else if (!IsRetired(pSwapchains[i]) && passthroughFn)
                {
                    passthroughFn(device, 1, &pSwapchains[i], &pMetadata[i]);
                }
            }
            return;
        }

        if (passthroughFn)
        {
            passthroughFn(device, swapchainCount, pSwapchains, pMetadata);
        }
    }

    VkResult PastTiming(VkDevice                              device,
                        VkSwapchainKHR                        swapchain,
                        uint32_t*                             pPresentationTimingCount,
                        VkPastPresentationTimingGOOGLE*       pPresentationTimings,
                        PFN_vkGetPastPresentationTimingGOOGLE fn)
    {
        FiLease lease(device);
        if (lease.fi && swapchain == lease.handle)
        {
            if (pPresentationTimingCount)
                *pPresentationTimingCount = 0;
            return VK_SUCCESS;
        }
        if (IsRetired(swapchain))
        {
            if (pPresentationTimingCount)
                *pPresentationTimingCount = 0;
            return VK_ERROR_OUT_OF_DATE_KHR;
        }
        return fn ? fn(device, swapchain, pPresentationTimingCount, pPresentationTimings) : VK_ERROR_EXTENSION_NOT_PRESENT;
    }

    VkResult RefreshCycle(VkDevice                            device,
                          VkSwapchainKHR                      swapchain,
                          VkRefreshCycleDurationGOOGLE*       pDisplayTimingProperties,
                          PFN_vkGetRefreshCycleDurationGOOGLE fn)
    {
        FiLease lease(device);
        if (lease.fi && swapchain == lease.handle)
        {
            return lease.fi->getRefreshCycleDuration(pDisplayTimingProperties);
        }
        if (IsRetired(swapchain))
            return VK_ERROR_OUT_OF_DATE_KHR;
        return fn ? fn(device, swapchain, pDisplayTimingProperties) : VK_ERROR_EXTENSION_NOT_PRESENT;
    }

    void ShutdownDevice(VkDevice device)
    {
        if (device == VK_NULL_HANDLE)
            return;
        VkSwapchainKHR active = VK_NULL_HANDLE;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (state.vkDevice == device)
                active = activeHandle;
        }
        if (active)
            DestroySwapchain(device, active, nullptr, nullptr);
        VkDevice fallbackDevice = VK_NULL_HANDLE;
        {
            std::lock_guard<std::mutex> lock(mutex);
            const bool                  wasTracked = (state.vkDevice == device || fiWrapperDevice == device || failedInitDevice == device);
            if (state.vkDevice == device)
            {
                activeHandle = VK_NULL_HANDLE;
                std::fill(std::begin(slots), std::end(slots), SlotState::Free);
                state.fiSwapchain.store(nullptr, std::memory_order_release);
                state.fiRecreationState.store(NGFiRecreationStateInactive, std::memory_order_release);
                state.ffxAcquireNextImage = nullptr;
                state.ffxSetHdrMetadata   = nullptr;

                state.interpolatedVkImage = VK_NULL_HANDLE;
                state.uiTextureVkImage    = VK_NULL_HANDLE;
                uiPremultiplied           = false;
                generatedTransferSrc.store(false, std::memory_order_release);
                state.imageFormat = VK_FORMAT_UNDEFINED;
                state.imageWidth  = 0;
                state.imageHeight = 0;
                state.bInterpolatedReady.store(false, std::memory_order_release);

                state.vkSwapchain             = VK_NULL_HANDLE;
                state.vkSurface               = VK_NULL_HANDLE;
                state.vkSwapchainFormat       = VK_FORMAT_UNDEFINED;
                state.vkSwapchainWidth        = 0;
                state.vkSwapchainHeight       = 0;
                state.vkSwapchainMinImages    = 3;
                state.vkSwapchainPreTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;

                state.vkDevice             = VK_NULL_HANDLE;
                state.vkPhysicalDevice     = VK_NULL_HANDLE;
                state.vkGameQueue          = VK_NULL_HANDLE;
                state.vkGameQueueFamily    = 0;
                state.vkPresentQueue       = VK_NULL_HANDLE;
                state.vkPresentQueueFamily = 0;
                state.physicalPresentCount.store(0, std::memory_order_release);
                state.lastPhysicalPresentNs.store(0, std::memory_order_release);
            }
            if (fiWrapperDevice == device)
            {
                fiWrapperDevice = VK_NULL_HANDLE;
                ResetFiVulkanWrapper();
            }
            if (failedInitDevice == device)
            {
                failedInitDevice = VK_NULL_HANDLE;
            }
            if (wasTracked && fiWrapperDevice == VK_NULL_HANDLE && state.vkDevice == VK_NULL_HANDLE)
            {
                state.fiRecreationState.store(NGFiRecreationStateInactive, std::memory_order_release);
            }
            fallbackDevice = state.vkDevice != VK_NULL_HANDLE ? state.vkDevice : fiWrapperDevice;
        }
        VkDevice expected = device;
        registeredDevice.compare_exchange_strong(expected, fallbackDevice, std::memory_order_acq_rel);
        ClearVkQueueSubmissionMutexes(device);
    }

    uint32_t Initialize(const VkDeviceContext* device)
    {
        std::lock_guard<std::mutex> lock(mutex);
        const bool canInit = device && device->vkDevice != VK_NULL_HANDLE && (fiWrapperDevice == VK_NULL_HANDLE || fiWrapperDevice == device->vkDevice);
        const bool ready   = canInit && InitFiVulkanWrapper(*device);
        if (ready)
        {
            fiWrapperDevice  = device->vkDevice;
            failedInitDevice = VK_NULL_HANDLE;
            registeredDevice.store(device->vkDevice, std::memory_order_release);
            state.fiRecreationState.store(NGFiRecreationStateInactive, std::memory_order_release);
        }
        else if (fiWrapperDevice == VK_NULL_HANDLE && state.vkDevice == VK_NULL_HANDLE)
        {
            if (device && device->vkDevice != VK_NULL_HANDLE)
                failedInitDevice = device->vkDevice;
            registeredDevice.store(VK_NULL_HANDLE, std::memory_order_release);
            state.fiRecreationState.store(NGFiRecreationStateUnavailable, std::memory_order_release);
            state.frameGenerationEnabled.store(false, std::memory_order_release);
        }
        return ready;
    }

    void GetStatus(NGFiLayerStatus* status)
    {
        if (!status)
            return;
        std::lock_guard<std::mutex> lock(mutex);
        *status                        = {};
        status->swapchainId            = Active() ? (generation ? generation : UINT64_C(1)) : 0;
        status->recreationState        = state.fiRecreationState.load(std::memory_order_acquire);
        status->frameGenerationEnabled = state.frameGenerationEnabled.load(std::memory_order_acquire);
        status->hasExtendedState       = 1;
        status->physicalPresentCount   = state.physicalPresentCount.load(std::memory_order_acquire);
        status->lastPhysicalPresentNs  = state.lastPhysicalPresentNs.load(std::memory_order_acquire);
    }

    constexpr size_t kMaxNestedLockedQueues = 16;
    struct ThreadLockedQueue
    {
        VkQueue     queue = VK_NULL_HANDLE;
        std::mutex* mutex = nullptr;
    };
    thread_local std::array<ThreadLockedQueue, kMaxNestedLockedQueues> tls_lockedQueues{};
    thread_local size_t                                                tls_lockedQueueCount = 0;

    void LockQueue(VkQueue queue)
    {
        std::mutex& mtx = GetVkQueueSubmissionMutex(queue, registeredDevice.load(std::memory_order_acquire));
        mtx.lock();
        FFX_ASSERT(tls_lockedQueueCount < tls_lockedQueues.size());
        if (tls_lockedQueueCount < tls_lockedQueues.size())
            tls_lockedQueues[tls_lockedQueueCount++] = {queue, &mtx};
    }

    void UnlockQueue(VkQueue queue)
    {
        for (size_t i = tls_lockedQueueCount; i > 0; --i)
        {
            if (tls_lockedQueues[i - 1].queue == queue)
            {
                std::mutex* mtx = tls_lockedQueues[i - 1].mutex;
                for (size_t j = i - 1; j + 1 < tls_lockedQueueCount; ++j)
                    tls_lockedQueues[j] = tls_lockedQueues[j + 1];
                tls_lockedQueues[--tls_lockedQueueCount] = {};
                mtx->unlock();
                return;
            }
        }
        FFX_ASSERT_MESSAGE(false, "UnlockQueue called without a matching LockQueue on this thread");
    }

    const NGFiRuntimeApi api
    {
        NGFiRuntimeVersion, sizeof(NGFiRuntimeApi),
            [](uint64_t layout, uint64_t size) -> void* { return layout == NGLayerSharedStateLayout && size == sizeof(state) ? &state : nullptr; }, Initialize,
            ShutdownDevice, CreateSwapchain, DestroySwapchain, GetImages, AcquireNextImage, AcquireNextImage2, QueuePresent, SetHdrMetadata, PastTiming,
            RefreshCycle, Configure, OnlyInterpolated, DirectOutput, Input,
#if FFX_PLATFORM_ANDROID || FFX_PLATFORM_LINUX
            ffxSetFrameInterpolationSwapchainPacingModeVK, ffxSetFrameInterpolationSwapchainTargetHzVK,
#else
            nullptr, nullptr,
#endif
            GetStatus, LockQueue, UnlockQueue, RecordPresent, NGLayerSetLogLevel, [](uint32_t enabled) { NGLayerSetLogTimestamps(enabled != 0); },
            WaitDeviceIdle
    };
}  // namespace

extern "C" NGFI_BACKEND_API const NGFiRuntimeApi* ffxGetFiRuntimeApiVK(uint64_t version, uint64_t size)
{
    return version == NGFiRuntimeVersion && size == sizeof(api) ? &api : nullptr;
}
