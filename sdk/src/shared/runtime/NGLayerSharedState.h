/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vulkan/vulkan.h>

class FrameInterpolationSwapChainVK;

// Published layouts are platform-specific. Windows retains the HDR pointer
// after acquire (5f53f788); Android retains the 152-byte ab604e4 prebuilt prefix.
// Never reorder fields, reuse reserved slots, or identify a layout by size alone.
struct NGLayerSharedState
{
    // Producer contract: interpolatedVkImage must match the current replacement
    // backbuffer/FI output format and extent, and be a same-device, single-sample
    // 2D color image with TRANSFER_SRC usage. Supply the final color encoding.
    // Before the copy, establish SHADER_READ_ONLY_OPTIMAL, producer-write
    // synchronization and access by the dispatch queue. Keep the image alive
    // and unmodified until GPU consumption completes. Publish metadata before
    // a release-store of bInterpolatedReady; this flag is not a GPU completion signal.
    // imageFormat describes uiTextureVkImage, not interpolatedVkImage.
    std::atomic<bool>         bInterpolatedReady{false};
    VkImage                   interpolatedVkImage{VK_NULL_HANDLE};
    VkImage                   uiTextureVkImage{VK_NULL_HANDLE};
    VkFormat                  imageFormat{VK_FORMAT_UNDEFINED};
    uint32_t                  imageWidth{0};
    uint32_t                  imageHeight{0};
    VkSwapchainKHR            vkSwapchain{VK_NULL_HANDLE};
    VkSurfaceKHR              vkSurface{VK_NULL_HANDLE};
    PFN_vkAcquireNextImageKHR ffxAcquireNextImage{nullptr};
#if !defined(__ANDROID__)
    PFN_vkSetHdrMetadataEXT ffxSetHdrMetadata{nullptr};
#endif
    // -1: unavailable, 0: inactive, 1: active (FG enablement is independent).
    std::atomic<int>                            fiRecreationState{0};
    VkDevice                                    vkDevice{VK_NULL_HANDLE};
    VkPhysicalDevice                            vkPhysicalDevice{VK_NULL_HANDLE};
    VkQueue                                     vkGameQueue{VK_NULL_HANDLE};
    uint32_t                                    vkGameQueueFamily{0};
    VkQueue                                     vkPresentQueue{VK_NULL_HANDLE};
    uint32_t                                    vkPresentQueueFamily{0};
    VkFormat                                    vkSwapchainFormat{VK_FORMAT_UNDEFINED};
    uint32_t                                    vkSwapchainWidth{0};
    uint32_t                                    vkSwapchainHeight{0};
    uint32_t                                    vkSwapchainMinImages{3};
    VkSurfaceTransformFlagBitsKHR               vkSwapchainPreTransform{VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR};
    std::atomic<FrameInterpolationSwapChainVK*> fiSwapchain{nullptr};
    std::atomic<int>                            reservedUiCompositionMode{1};
    std::atomic<bool>                           reservedUiCompositionModeIsOptionB{true};
#if defined(__ANDROID__)
    std::atomic<bool> reservedUseSwappy{false};
#endif
    std::atomic<bool> frameGenerationEnabled{false};
#if defined(__ANDROID__)
    // Start extensions beyond the entire published object, including tail padding.
    alignas(8) std::atomic<bool> onlyPresentInterpolated{false};
#else
    std::atomic<bool> onlyPresentInterpolated{false};
#endif
    std::atomic<uint64_t> physicalPresentCount{0};
    std::atomic<uint64_t> lastPhysicalPresentNs{0};
    std::atomic<bool>     realFrameHasUi{false};
#if defined(__ANDROID__)
    PFN_vkSetHdrMetadataEXT ffxSetHdrMetadata{nullptr};
#endif
};

#if defined(__ANDROID__)
inline constexpr uint64_t NGLayerSharedStateLayout = 0x414e445200000001ull;  // ANDR v1
static_assert(sizeof(NGLayerSharedState) == 192);
static_assert(offsetof(NGLayerSharedState, fiRecreationState) == 64);
static_assert(offsetof(NGLayerSharedState, fiSwapchain) == 136);
static_assert(offsetof(NGLayerSharedState, reservedUseSwappy) == 149);
static_assert(offsetof(NGLayerSharedState, frameGenerationEnabled) == 150);
static_assert(offsetof(NGLayerSharedState, onlyPresentInterpolated) == 152);
static_assert(offsetof(NGLayerSharedState, ffxSetHdrMetadata) == 184);
#else
inline constexpr uint64_t NGLayerSharedStateLayout = 0x57494e4400000001ull;  // WIND v1
static_assert(sizeof(NGLayerSharedState) == 184);
static_assert(offsetof(NGLayerSharedState, ffxSetHdrMetadata) == 64);
static_assert(offsetof(NGLayerSharedState, fiRecreationState) == 72);
static_assert(offsetof(NGLayerSharedState, fiSwapchain) == 144);
static_assert(offsetof(NGLayerSharedState, frameGenerationEnabled) == 157);
static_assert(offsetof(NGLayerSharedState, physicalPresentCount) == 160);
static_assert(offsetof(NGLayerSharedState, realFrameHasUi) == 176);
#endif

using PFN_NGLayerGetSharedStateV1 = NGLayerSharedState* (*)(uint64_t layout, uint64_t size);
