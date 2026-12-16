/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include "../ffx_api.h"
#include "../ffx_api_types.h"
#include <vulkan/vulkan.h>

#define FFX_API_EFFECT_ID_LAYER_VK                            0x00100000u
#define FFX_API_QUERY_DESC_TYPE_LAYER_CONTEXT_VK              0x00100001u
#define FFX_API_CONFIGURE_DESC_TYPE_LAYER_INPUT_VK            0x00100002u
#define FFX_API_QUERY_DESC_TYPE_LAYER_STATUS_VK               0x00100003u
#define FFX_API_QUERY_DESC_TYPE_LAYER_DIRECT_OUTPUT_VK        0x00100004u
#define FFX_API_CONFIGURE_DESC_TYPE_LAYER_QUEUE_ROLES_VK      0x00100005u
#define FFX_API_CONFIGURE_DESC_TYPE_LAYER_FRAME_GENERATION_VK 0x00100006u
#define FFX_API_CONFIGURE_DESC_TYPE_LAYER_PACING_MODE_VK      0x00100007u
#define FFX_API_CONFIGURE_DESC_TYPE_LAYER_TARGET_HZ_VK        0x00100008u
#define FFX_API_CONFIGURE_DESC_TYPE_LAYER_PACING_ENABLE_VK    0x00100009u

/// Pass to ffxQuery(nullptr, ...). Returns a borrowed, SDK-owned Layer access
/// context, not an FGSC context. Does not initialize Vulkan or replace a swapchain.
/// The SDK and Layer modules must remain loaded while the context is used.
/// Repeated queries for the same module return the same context. Only one Layer
/// module is supported per SDK module. Do not destroy this context.
/// Returns FFX_API_RETURN_NO_PROVIDER when the Layer build does not include FI
/// pacing support (such as Linux builds).
/// All descriptors in this header require a null header.pNext in version 1.
struct ffxQueryDescLayerContextVK
{
    ffxQueryDescHeader header;
    void*              layerModule;  ///< Borrowed dlopen/GetModuleHandle handle; not retained by the SDK.
    ffxContext*        pOutContext;  ///< Required synchronous output; cleared on failure.
};

/// Opt in to Layer FI swapchain wrapping and pacing. pacingEnabled is 0 or 1,
/// default 0. Configure before vkCreateDevice; once device creation begins,
/// further calls return FFX_API_RETURN_ERROR_PARAMETER without changing it,
/// including after swapchain recreation. No runtime switching is supported.
/// When disabled, extension/feature injection is unchanged, FI device setup is
/// skipped, and presentation calls pass through to Vulkan without FI wrapping.
/// Other Layer configuration does not implicitly enable pacing.
/// Serialize with device creation and other Layer calls. Copied synchronously;
/// the descriptor is not retained. Missing setter returns NO_PROVIDER.
struct ffxConfigureDescLayerPacingEnableVK
{
    ffxConfigureDescHeader header;
    uint32_t               pacingEnabled;
};

/// Optional queue-role selection before Vulkan device creation. Request these
/// queues in VkDeviceCreateInfo; the game queue must support graphics and
/// compute, and the presentation queue must support surface presentation (and
/// transfer; graphics and compute are optional, and the Layer automatically
/// selects the composition queue based on queue capabilities). A distinct
/// presentation queue is reserved for the Layer. The SDK does not create or
/// validate queues.
/// Serialize with device creation and all other Layer calls. Metadata is consumed
/// synchronously. Missing Layer setter export returns FFX_API_RETURN_NO_PROVIDER.
struct ffxConfigureDescLayerQueueRolesVK
{
    ffxConfigureDescHeader header;
    uint32_t               gameQueueFamily;
    uint32_t               gameQueueIndex;
    uint32_t               presentQueueFamily;
    uint32_t               presentQueueIndex;
};

/// Set frameGenerationEnabled to 0 or 1. When 0, FI swapchain presentation
/// uses passthrough of rendered frames without generated-frame or separate UI
/// composition. May be set before Vulkan initialization
/// and reapplied after swapchain creation. Directly configures the SDK-owned
/// FI runtime under its lifecycle lock. Serialize with present,
/// configuration and lifecycle changes; the descriptor is not retained.
/// The queried Layer must use the same compatible SDK runtime.
struct ffxConfigureDescLayerFrameGenerationVK
{
    ffxConfigureDescHeader header;
    uint32_t               frameGenerationEnabled;
};

/// Frame-pacing mode for Android FI swapchains. Across all modes, CPU
/// deadline waits apply a proportional semaphore wakeup discount
/// min(1 ms, refresh / 8), and <=60 Hz targets (interval >= 15 ms) hold
/// vkQueuePresentKHR until P1 release to reduce end-to-end latency.
enum FfxApiLayerPacingModeVK
{
    FFX_API_LAYER_PACING_MODE_SOURCE_TARGET = 0,  ///< Pace using CPU deadlines without display phase feedback.
    FFX_API_LAYER_PACING_MODE_FEEDBACK =
        1,  ///< Use display phase feedback (FIFO VK_GOOGLE_display_timing desiredPresentTime on fractional refresh) when available.
    FFX_API_LAYER_PACING_MODE_RELATIVE_DEADLINE = 2,  ///< Advance an ideal deadline and rebase after large delays.
};

/// Android pacing mode. Set framePacingMode to a value from
/// FfxApiLayerPacingModeVK; the default is FFX_API_LAYER_PACING_MODE_FEEDBACK.
/// Does not change the target rate.
/// The value is copied synchronously and applied at the next FI swapchain
/// creation or recreation. The current swapchain is unchanged.
/// The descriptor is not retained.
/// An unsupported platform or missing setter returns FFX_API_RETURN_NO_PROVIDER.
/// Serialize with Layer configuration and lifecycle calls. The mode/Hz
/// environment variables and Android properties are not read.
struct ffxConfigureDescLayerPacingModeVK
{
    ffxConfigureDescHeader header;
    uint32_t               framePacingMode;
};

/// Android target output rate. Set targetOutputHz to
/// 0 (automatic, default) or 1..1000. Does not change the pacing mode.
/// Uses the same initialization, lifetime, synchronization and error contracts
/// as ffxConfigureDescLayerPacingModeVK.
struct ffxConfigureDescLayerTargetHzVK
{
    ffxConfigureDescHeader header;
    uint32_t               targetOutputHz;
};

enum FfxApiLayerInputFlagsVK
{
    FFX_API_LAYER_INPUT_GENERATED_VK              = 1u << 0,
    FFX_API_LAYER_INPUT_UI_VK                     = 1u << 1,
    FFX_API_LAYER_INPUT_REAL_FRAME_UI_VK          = 1u << 2,
    FFX_API_LAYER_INPUT_UI_PREMUL_VK              = 1u << 3,
    FFX_API_LAYER_INPUT_GENERATED_TRANSFER_SRC_VK = 1u << 4,
};

/// Updates only the fields selected by flags. Unselected fields are ignored.
/// GENERATED: null generatedImage cancels local-image publication, without
/// disarming direct output. GENERATED_TRANSFER_SRC: when set with GENERATED and
/// a non-null generatedImage, indicates that generatedImage is already in
/// VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL with producer writes synchronized for
/// transfer reads, so the Layer skips the SHADER_READ_ONLY_OPTIMAL round trip
/// and leaves generatedImage in VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL. Ignored
/// without GENERATED or with null generatedImage. UI: null uiImage clears UI. Non-null images require
/// nonzero width/height matching the active output. realFrameHasUi is 0 or 1.
/// UI_PREMUL: non-null UI updates contain RGB already multiplied by alpha;
/// otherwise each non-null UI update selects straight alpha. The mode is
/// retained with the UI until its next update. UI_PREMUL is ignored without
/// UI or with null uiImage; clearing UI resets the mode to straight alpha.
/// Separate UI composition (including realFrameHasUi = 0) runs only while
/// frame generation is active; passthrough presentation copies the rendered
/// frame directly without composing uiImage.
///
/// Images follow the existing Layer contract: same-device, single-sample 2D,
/// transfer-source usage, shader-read-only layout (or transfer-source layout
/// for generatedImage when GENERATED_TRANSFER_SRC is set), matching
/// extent/orientation and generated-image format. uiFormat describes UI only
/// and must be VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM,
/// VK_FORMAT_A2B10G10R10_UNORM_PACK32, or VK_FORMAT_R16G16B16A16_SFLOAT for
/// non-null uiImage updates. Non-null image updates require an active FI
/// swapchain. Invalid image dimensions or unsupported uiFormat values return
/// ERROR_PARAMETER without changing any input or policy.
/// Clears and policy-only updates do not require an active swapchain and ignore
/// unselected image metadata.
/// Metadata is copied before return. A non-null generatedImage applies only to
/// the next present; a non-null uiImage remains active across subsequent
/// presents until replaced or cleared with VK_NULL_HANDLE. Images are borrowed
/// until GPU consumption of every present using them completes. OK publishes CPU
/// metadata, not GPU completion. Producer-write dependencies, ownership
/// transfers and safe reuse remain the caller's duty.
/// Serialize input updates with present, waits and lifecycle changes; do not mix
/// this API and direct shared-state writes for the same input.
struct ffxConfigureDescLayerInputVK
{
    ffxConfigureDescHeader header;
    uint32_t               flags;
    uint32_t               realFrameHasUi;
    VkImage                generatedImage;
    VkImage                uiImage;
    VkFormat               uiFormat;
    uint32_t               width;
    uint32_t               height;
};

enum FfxApiLayerRecreationStateVK
{
    FFX_API_LAYER_RECREATION_STATE_UNAVAILABLE = -1,  ///< FI Vulkan wrapper is unavailable.
    FFX_API_LAYER_RECREATION_STATE_INACTIVE    = 0,   ///< No FI swapchain is active.
    FFX_API_LAYER_RECREATION_STATE_ACTIVE      = 1,   ///< An FI swapchain is active, regardless of frame generation enablement.
};

/// Synchronous snapshot, not a GPU-completion or resource-lifetime lease.
/// swapchainId is an opaque identity for comparison only, not a usable handle.
/// An identity may be reused after swapchain destruction.
struct FfxApiLayerStatusVK
{
    uint64_t swapchainId;
    uint64_t physicalPresentCount;
    uint64_t lastPhysicalPresentNs;
    int32_t  recreationState;  ///< A value from FfxApiLayerRecreationStateVK.
    uint32_t frameGenerationEnabled;
    uint32_t hasExtendedState;  ///< Existing Layer extension fields (present statistics and real-frame UI policy) are available.
};

struct ffxQueryDescLayerStatusVK
{
    ffxQueryDescHeader          header;
    struct FfxApiLayerStatusVK* pOutStatus;  ///< Required synchronous output.
};

enum FfxApiLayerOutputStatusVK
{
    FFX_API_LAYER_OUTPUT_UNAVAILABLE_VK = 0,
    FFX_API_LAYER_OUTPUT_READY_VK       = 1,
    FFX_API_LAYER_OUTPUT_BUSY_VK        = 2,
};

/// Dimension-aware, one-shot direct-output acquisition, with the existing V2
/// contract. On OK, inspect status; only READY permits writing output.
/// BUSY/UNAVAILABLE permit local-image fallback; runtime errors do not.
/// The SDK-owned FI runtime supplies the output; an inactive FI is UNAVAILABLE.
/// output is cleared unless READY. Fully write READY output, preserve returned
/// state/flags, and include its writes in present-wait dependencies. Query each
/// frame and serialize query/dispatch/present with configuration and recreation.
struct ffxQueryDescLayerDirectOutputVK
{
    ffxQueryDescHeader    header;
    uint32_t              width;
    uint32_t              height;
    uint32_t              status;
    struct FfxApiResource output;
};
