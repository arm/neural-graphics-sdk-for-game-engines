<!--
/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */
-->

# NFRU Single-Module Frame Pacing Integration

Single-module frame pacing manages the presentation and pacing of rendered and generated frames, with support for UI composition. It provides an optional presentation solution for applications using NFRU, integrated through the NG Vulkan Layer (`VK_LAYER_ARM_NG`).

## Table of Contents

- [Platform Support](#platform-support)
- [Integration Guidelines](#integration-guidelines)
  - [Requirements and supported configuration](#requirements-and-supported-configuration)
  - [Frame pacing overview](#frame-pacing-overview)
  - [Build and deploy](#build-and-deploy)
  - [Enable before Vulkan initialization](#enable-before-vulkan-initialization)
  - [Placement in the frame](#placement-in-the-frame)
  - [Header Files](#header-files)
  - [API Interface](#api-interface)
    - [Frame pacing modes](#frame-pacing-modes)
    - [Initialization](#initialization)
    - [ffxQuery](#ffxquery)
    - [ffxConfigure](#ffxconfigure)
  - [Input Resources](#input-resources)
    - [Providing the generated image](#providing-the-generated-image)
    - [Providing UI](#providing-ui)
  - [Lifetime and synchronization](#lifetime-and-synchronization)
  - [Runtime logging](#runtime-logging)
  - [Troubleshooting](#troubleshooting)
- [Limitations](#limitations)
- [Integration Checklist](#integration-checklist)

## Platform Support

| OS | Architecture |
|----|--------------|
| Android | AArch64 |

## Integration Guidelines

### Requirements and supported configuration

Vulkan 1.3 or later is required. Enable the NFRU extensions and features described in the [User Guide](../user_guide.md#enable-vulkan-extensions).

This integration supports a single primary Vulkan rendering path in Game Mode. See [Limitations](#limitations) for the supported instance, device, and swapchain configuration.

Configure the queues as follows:

- **Game queue:** supports graphics and compute operations. It can be shared with the engine.
- **Presentation queue:** supports surface presentation and transfer operations; graphics and compute support is optional. When the presentation queue also supports graphics and compute, composition runs on the presentation queue; otherwise the Layer automatically composes on the game queue and copies to the presentation queue. If different from the game queue, it must be reserved for the Layer and must not be used for engine submissions. The Layer preserves the queue priorities supplied in `VkDeviceQueueCreateInfo`.

Use `ffxConfigure` with `ffx::ConfigureDescLayerQueueRolesVK` before Vulkan device creation to configure the queues, as described in [Initialization](#initialization). If not configured, the default `(family, index)` pairs are `(0, 0)` for the game queue and `(0, 1)` for the presentation queue. If only one queue is available, or both roles use the same queue, only rendered frames are presented.

### Frame pacing overview

The generated frame is presented before the corresponding rendered frame.

Frame pacing schedules the presentation of generated and rendered frames, aiming for consistent frame display durations and smoother motion. The selected pacing mode determines how presentation is scheduled.

![NFRU frame pacing timing overview](../images/nfru_frame_pacing.svg)

*Conceptual presentation flow; equal-height display slots illustrate the pacing goal, not measured timing.*

### Build and deploy

The standard shared SDK build (`FFX_BUILD_AS_DLL=ON`) also builds the NG Vulkan Layer (`FFX_BUILD_NGLAYER=ON` by default; static SDK builds omit the Layer because it requires the shared SDK runtime). Follow the [SDK build instructions](../user_guide.md#build-the-sdk) in the User Guide.

The Layer library and manifest are generated in `bin/`:

| Layer library | Manifest |
| --- | --- |
| `libVkLayer_arm_NG_android.so` | `VkLayer_arm_NG_android.json` |

Follow the [SDK integration instructions](../user_guide.md#add-the-sdk-to-your-project) in the User Guide. On Android, package `libVkLayer_arm_NG_android.so` alongside the SDK shared library under `lib/arm64-v8a/` in the APK.

### Enable before Vulkan initialization

Enable `VK_LAYER_ARM_NG` before creating the Vulkan instance by adding it to `VkInstanceCreateInfo::ppEnabledLayerNames`. Packaging or loading the Layer library alone does not enable the Layer.

Layer pacing is disabled by default, independently of enabling the Vulkan Layer.
Before `vkCreateDevice`, set `ffx::ConfigureDescLayerPacingEnableVK::pacingEnabled`
to `1` using `ffxConfigure`. Device creation locks this setting for the loaded
Layer's lifetime; later calls return `FFX_API_RETURN_ERROR_PARAMETER`, even after
swapchain recreation. Runtime switching is not supported.

With pacing disabled, the Layer retains its extension/feature injection, skips
FI device initialization and FI queue capture, and forwards swapchain and queue
operations to Vulkan without FI wrapping. Queue roles, pacing mode, target rate,
and frame-generation configuration do not enable pacing implicitly. The borrowed
Layer access context remains available; no FI swapchain exists, status is inactive,
and direct output is unavailable.

### Placement in the frame

Make the NFRU-generated image and optional UI image available before presenting the corresponding rendered frame.

![NFRU presentation integration](../images/nfru_layer_presentation.svg)

After configuration, continue presenting rendered frames through the application's normal `vkQueuePresentKHR` path. The SDK frame-interpolation (FI) swapchain manages presentation and pacing of both generated and rendered frames.

### Header Files

Include the public SDK C++ Layer API header. The examples also use the standard library for error reporting:

```cpp
#include <ffx_api/vk/ffx_api_layer.hpp>
#include <cstdio>
```

### API Interface

The Layer integration uses the API defined in [ffx_api.h](../../ffx-api/include/ffx_api/ffx_api.h).

- `ffxQuery`
- `ffxConfigure`

For descriptions of the core API functions and return codes, see [Developer Guide — Core API](../user_guide.md#core-api).

#### Frame pacing modes

The target presentation interval is calculated from a configured nonzero output rate or, by default, a display refresh rate recognized during swapchain creation. If neither is available, it is derived from the estimated source-frame submission interval divided by the number of frames to present.

When the display refresh period is known, the target presentation interval is at least as long as that period.

When the reported refresh rate rounds to the configured whole-Hz target, pacing uses the reported refresh period directly. This follows the display cadence when, for example, a 60 Hz target has a reported refresh rate of 60.09 Hz. Other target and refresh combinations retain their configured interval, subject to the refresh-period minimum.

Single-module frame pacing provides three pacing modes:

| Value | Mode | Behavior |
| --- | --- | --- |
| `0` | `source-target` | Schedule presentation using CPU deadlines derived from the calculated interval. |
| `1` | `feedback` (default) | Schedule presentation using CPU deadlines, aligning them with the display refresh cycle using actual presentation-time feedback. This alignment requires the application to enable `VK_GOOGLE_display_timing` on a supporting device. |
| `2` | `relative-delay` | Advance a persistent CPU deadline from the previous successful submission, preserving phase through small delays and rebasing after larger delays to avoid catch-up bursts. |

Outside RenderDoc capture, when the presentation queue supports graphics and compute, GPU composition is submitted before waiting for the CPU presentation deadline, and rendered-frame pacing reconciles against the generated frame's GPU completion; when composition runs on the game queue or under RenderDoc capture, CPU pacing is applied before acquiring the next output image. Modes `0` and `1` target the next unoccupied presentation slot from the current time (aligning to the display refresh grid in mode `1`), while mode `2` skips pacing until a previous successful present is available. Mode `2` advances an ideal CPU timeline by the calculated output interval rather than adding a full delay to the current CPU time on every output. It subtracts the composition and safety lead, capped at half an interval. If the next deadline would fall less than half an interval after the previous submission timestamp, it rebases the ideal timeline to that timestamp. Reset and material refresh changes clear the ideal timeline. Submission timestamps are CPU timestamps, not actual display times.

If `VK_GOOGLE_display_timing` is unavailable or not enabled, mode `1` continues CPU-deadline pacing without feedback alignment. Use the `[FISwapchain]` display-timing logs to check availability and query failures.

With display timing available, mode `1` follows presentation phase when the requested rate matches one or two display refresh periods after rounding to the nearest hertz. For example, a 60 Hz target on a roughly 120 Hz display uses two refresh periods per output; other ratios retain the requested interval without gradual phase following.

When mode `1` uses a target matching one or two reported refresh periods, CPU pacing tracks a separate refresh phase. Feedback phase changes move both this phase and the ideal clock together, by at most 0.25 ms or one eighth of a refresh per output. If a correction would cause or coincide with overdue recovery, pacing retains the original recovery behavior and reinitializes the tracked phase. Reset and material refresh changes also reset this phase. Other modes and nonmatching targets retain their existing behavior.

Mode `1` (`feedback`) is used by default. To select a different mode or set a target output rate, submit the following descriptors in separate `ffxConfigure` calls:

| C++ descriptor | Field | Values |
| --- | --- | --- |
| `ffx::ConfigureDescLayerPacingModeVK` | `framePacingMode` | `0`, `1`, or `2`; default `1`. Does not change the target output rate. |
| `ffx::ConfigureDescLayerTargetHzVK` | `targetOutputHz` | `0` for automatic timing (default), or `1` to `1000` Hz. Does not change the pacing mode. |

The configured output rate is a pacing target. The achievable rate is limited by rendering and frame-generation performance, GPU presentation work, and the display refresh rate.

Set these values before swapchain creation, as shown in [Initialization](#initialization); later changes take effect on recreation.

These pacing modes are separate from Vulkan `VkPresentModeKHR`.

#### Initialization

1. Obtain a handle to the loaded NG Vulkan Layer library for resolving its exported functions.
2. Obtain the Layer access context as described in [Obtaining the Layer access context](#obtaining-the-layer-access-context).
3. Before creating the Vulkan device, enable pacing using `ffx::ConfigureDescLayerPacingEnableVK` with `pacingEnabled = 1`.
4. Optionally, configure queue roles before creating the Vulkan device using `ffx::ConfigureDescLayerQueueRolesVK`. Request the configured queues in `VkDeviceCreateInfo` and ensure they meet the [queue requirements](#requirements-and-supported-configuration). Queue roles may be configured before or after the pacing-enable call; they are used only when pacing is enabled.
5. Optionally, configure pacing mode and target output rate as described in [Frame pacing modes](#frame-pacing-modes).
6. After swapchain creation, use `ffx::ConfigureDescLayerFrameGenerationVK` with `frameGenerationEnabled = 1` to enable presentation of generated frames alongside rendered frames. Setting it to `0` keeps the FI swapchain wrapped and presents the rendered frame once; setting it back to `1` restores generated/real-frame presentation without recreating the swapchain.

Sample code with explicit queue configuration:

```cpp
// Before device creation.
if (!layerHandle)
{
    std::fprintf(stderr, "NG Vulkan Layer is not loaded.\n");
    return;
}

ffx::Context layerContext = nullptr;
ffx::QueryDescLayerContextVK contextQuery{};
contextQuery.layerModule = layerHandle;
contextQuery.pOutContext = &layerContext;

const auto contextResult = ffx::Query(contextQuery);
if (contextResult != ffx::ReturnCode::Ok)
{
    std::fprintf(stderr, "Layer context query failed: %u\n", static_cast<unsigned>(contextResult));
    return;
}

ffx::ConfigureDescLayerPacingEnableVK pacing{};
pacing.pacingEnabled = 1;
const auto pacingResult = ffx::Configure(layerContext, pacing);
if (pacingResult != ffx::ReturnCode::Ok)
{
    std::fprintf(stderr, "Layer pacing enable failed: %u\n", static_cast<unsigned>(pacingResult));
    return;
}

ffx::ConfigureDescLayerQueueRolesVK queues{};
queues.gameQueueFamily = gameFamily;
queues.gameQueueIndex = gameIndex;
queues.presentQueueFamily = presentFamily;
queues.presentQueueIndex = presentIndex;

const auto queueResult = ffx::Configure(layerContext, queues);
if (queueResult != ffx::ReturnCode::Ok)
{
    std::fprintf(stderr, "Layer queue-role configuration failed: %u\n", static_cast<unsigned>(queueResult));
    return;
}

ffx::ConfigureDescLayerPacingModeVK mode{};
mode.framePacingMode = 0;
const auto modeResult = ffx::Configure(layerContext, mode);
if (modeResult != ffx::ReturnCode::Ok)
{
    std::fprintf(stderr, "Layer pacing-mode configuration failed: %u\n", static_cast<unsigned>(modeResult));
    return;
}

ffx::ConfigureDescLayerTargetHzVK rate{};
rate.targetOutputHz = 120;
const auto rateResult = ffx::Configure(layerContext, rate);
if (rateResult != ffx::ReturnCode::Ok)
{
    std::fprintf(stderr, "Layer target-rate configuration failed: %u\n", static_cast<unsigned>(rateResult));
    return;
}
```

```cpp
// After successful Layer initialization and swapchain creation.
ffx::ConfigureDescLayerFrameGenerationVK frameGeneration{};
frameGeneration.frameGenerationEnabled = 1;
const auto frameGenerationResult = ffx::Configure(layerContext, frameGeneration);
if (frameGenerationResult != ffx::ReturnCode::Ok)
{
    std::fprintf(stderr, "Layer frame-generation configuration failed: %u\n", static_cast<unsigned>(frameGenerationResult));
    return;
}
```

#### ffxQuery

First call `ffxQuery(nullptr, ...)` to obtain the Layer access context. Once it succeeds, use `ffxQuery(&layerContext, ...)` and `ffxConfigure(&layerContext, ...)` for subsequent Layer queries and input configuration.

Value-initialize all C++ Layer descriptors with `{}` and leave `header.pNext` null.

##### Obtaining the Layer access context

Use `ffx::QueryDescLayerContextVK`, setting `layerModule` to the loaded Layer library handle and `pOutContext` to `&layerContext`, as shown in [Initialization](#initialization).

The SDK manages the Layer access context; do not destroy it. Keep both the SDK and Layer libraries loaded while using it.

##### Querying Layer status

Use `ffx::QueryDescLayerStatusVK` to query the current Layer status, for example after swapchain creation or recreation.

```cpp
FfxApiLayerStatusVK status{};
ffx::QueryDescLayerStatusVK statusQuery{};
statusQuery.pOutStatus = &status;

const auto statusResult = ffx::Query(layerContext, statusQuery);
if (statusResult != ffx::ReturnCode::Ok)
{
    std::fprintf(stderr, "Layer status query failed: %u\n", static_cast<unsigned>(statusResult));
    return;
}
```

When `status.recreationState` is `1`, the FI swapchain is active. Use `ffxConfigure` to provide generated and UI images to the Layer.

##### Optional direct output

Use `ffx::QueryDescLayerDirectOutputVK` to request an FI swapchain output image that NFRU can write to directly, avoiding the generated-image copy. Set `width` and `height` to the expected output dimensions.

When the query returns `FFX_API_LAYER_OUTPUT_READY_VK`, use the returned resource as `outputs[0]` in the NFRU dispatch. Preserve its state and flags and write the entire image.

Sample code, using `dispatchDesc` already initialized as described in the [NFRU guide](NFRU.md):

```cpp
ffx::QueryDescLayerDirectOutputVK directQuery{};
directQuery.width = outputWidth;
directQuery.height = outputHeight;

const auto directResult = ffx::Query(layerContext, directQuery);
if (directResult != ffx::ReturnCode::Ok)
{
    std::fprintf(stderr, "Layer direct-output query failed: %u\n", static_cast<unsigned>(directResult));
    return;
}

if (directQuery.status == FFX_API_LAYER_OUTPUT_READY_VK)
{
    dispatchDesc.outputs[0] = directQuery.output;

    // Clear stale local-image readiness without disarming direct output.
    ffx::ConfigureDescLayerInputVK clearLocalInput{};
    clearLocalInput.flags = FFX_API_LAYER_INPUT_GENERATED_VK;

    const auto clearResult = ffx::Configure(layerContext, clearLocalInput);
    if (clearResult != ffx::ReturnCode::Ok)
    {
        std::fprintf(stderr, "Layer local-image clear failed: %u\n", static_cast<unsigned>(clearResult));
        return;
    }
}
else if (directQuery.status == FFX_API_LAYER_OUTPUT_BUSY_VK ||
         directQuery.status == FFX_API_LAYER_OUTPUT_UNAVAILABLE_VK)
{
    // Use an application-owned dispatch output and publish it through Configure
    // after successful NFRU dispatch.
}
else
{
    std::fprintf(stderr, "Unexpected Layer direct-output status: %u\n", static_cast<unsigned>(directQuery.status));
    return;
}
```

#### ffxConfigure

Use `ffx::Configure(layerContext, descriptor)` to submit one of the following descriptors:

| C++ descriptor | Purpose | Timing |
| --- | --- | --- |
| `ffx::ConfigureDescLayerPacingEnableVK` | Opt in to FI swapchain wrapping and pacing; default disabled. | Before Vulkan device creation; locked when device creation begins. |
| `ffx::ConfigureDescLayerQueueRolesVK` | Select the game and presentation queue roles. | Before Vulkan device creation. |
| `ffx::ConfigureDescLayerFrameGenerationVK` | Set `frameGenerationEnabled` to `0` (passthrough of rendered frames) or `1` (frame generation). | After swapchain creation. |
| `ffx::ConfigureDescLayerPacingModeVK` | Select the pacing mode independently of the target output rate. | Applied on swapchain creation or recreation. |
| `ffx::ConfigureDescLayerTargetHzVK` | Select the target output rate independently of the pacing mode. | Applied on swapchain creation or recreation. |
| `ffx::ConfigureDescLayerInputVK` | Provide generated/UI images and configure the real-frame UI policy. | Before presenting the corresponding rendered frame. |

### Input Resources

Input images must meet the following requirements:

| Resource | Required contract |
| --- | --- |
| NFRU-generated image | Use a single-sample 2D NFRU-generated image on the same Vulkan device, corresponding to the current rendered frame. Its format, extent, and orientation must match the active swapchain. |
| UI image (optional) | An optional, single-sample 2D image on the same Vulkan device, matching the swapchain extent and orientation, using `VK_FORMAT_R8G8B8A8_UNORM`, `VK_FORMAT_B8G8R8A8_UNORM`, `VK_FORMAT_A2B10G10R10_UNORM_PACK32`, or `VK_FORMAT_R16G16B16A16_SFLOAT`. Include `VK_IMAGE_USAGE_TRANSFER_SRC_BIT` and use `VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`. |

Non-null generated/UI image updates require an active FI swapchain and nonzero
`width`/`height` matching its output resources. Invalid dimensions or unsupported
`uiFormat` values return `FFX_API_RETURN_ERROR_PARAMETER` without changing any
previously published image, alpha mode, or real-frame UI policy. Null-image clears
and policy-only updates remain valid without an active swapchain; unselected image
metadata is ignored.
The SDK validates the supplied extent and `uiFormat` metadata, not the actual
properties of a bare `VkImage`. Device, usage, layout, format, and lifetime
requirements remain the caller's responsibility.

#### Providing the generated image

##### Application-owned image

For the application-owned image path, create the generated image with `VK_IMAGE_USAGE_TRANSFER_SRC_BIT`. By default the Layer expects `VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`, transitions to `VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL` for copying, and restores `VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`. To avoid that layout round trip when the generated image is already in `VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL` (with prior producer writes synchronized for transfer reads), also set `FFX_API_LAYER_INPUT_GENERATED_TRANSFER_SRC_VK`; the Layer will copy directly without transitioning the generated image and leave it in `VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL`.

Call `ffxConfigure` with `FFX_API_LAYER_INPUT_GENERATED_VK` to provide the generated image before presenting the corresponding rendered frame.

Sample code:

```cpp
ffx::ConfigureDescLayerInputVK generatedInput{};
generatedInput.flags = FFX_API_LAYER_INPUT_GENERATED_VK;
generatedInput.generatedImage = generatedImage;
generatedInput.width = outputWidth;
generatedInput.height = outputHeight;

const auto generatedResult = ffx::Configure(layerContext, generatedInput);
if (generatedResult != ffx::ReturnCode::Ok)
{
    std::fprintf(stderr, "Layer generated-image configuration failed: %u\n", static_cast<unsigned>(generatedResult));
    return;
}
```

The `flags` field selects which inputs to update. Unselected inputs remain unchanged. Set at least one flag, using only supported bits.

Set `width` and `height` to the active swapchain extent when providing a generated image. Each provided generated image is consumed once by the upcoming present; when neither direct output nor a valid application-owned generated image is provided for a frame, the interpolated output is omitted—presenting only the rendered frame when real-frame presentation is enabled, or no physical frame when only-present-generated mode is selected. To clear a previously provided generated image before presenting, configure `FFX_API_LAYER_INPUT_GENERATED_VK` with `generatedImage = VK_NULL_HANDLE`.

##### Direct output

Use the resource obtained in [Optional direct output](#optional-direct-output) as `outputs[0]` in the NFRU dispatch. No `ffxConfigure` call is required to provide this generated image.

#### Providing UI

Call `ffxConfigure` with `FFX_API_LAYER_INPUT_UI_VK` to provide a separate straight-alpha UI image before presenting the corresponding rendered frame.

For premultiplied-alpha UI, also set `FFX_API_LAYER_INPUT_UI_PREMUL_VK`. The UI RGB must already be multiplied by its alpha; the SDK selects its existing premultiplied composition shader and does not convert the input texture. Composition uses `background * (1 - ui.a) + ui.rgb` for premultiplied UI, or `background * (1 - ui.a) + ui.rgb * ui.a` for straight-alpha UI.

Each non-null UI update replaces the saved alpha mode: omitting `FFX_API_LAYER_INPUT_UI_PREMUL_VK` selects straight alpha. Requests without `FFX_API_LAYER_INPUT_UI_VK` preserve the existing UI and alpha mode, ignoring the premultiplied flag. A null UI update clears the UI and resets the mode to straight alpha.

Select `FFX_API_LAYER_INPUT_REAL_FRAME_UI_VK` and set `realFrameHasUi` to `1` if the rendered frame already contains UI, so the supplied UI is composed only onto the generated frame. Set it to `0` if both generated and rendered frames need UI composition. Separate UI composition runs only while frame generation is active (`frameGenerationEnabled = 1` with distinct game and presentation queues); when `frameGenerationEnabled` is `0` or single-queue fallback is active, presentation uses passthrough of the rendered frame without composing `uiImage`, so the application must render UI into the real frame itself.

Sample code:

```cpp
ffx::ConfigureDescLayerInputVK uiInput{};
uiInput.flags = FFX_API_LAYER_INPUT_UI_VK | FFX_API_LAYER_INPUT_REAL_FRAME_UI_VK;
uiInput.uiImage = uiImage; // VK_NULL_HANDLE when no UI image is supplied.
uiInput.uiFormat = uiFormat;
uiInput.width = outputWidth;
uiInput.height = outputHeight;
uiInput.realFrameHasUi = realFrameAlreadyContainsUi ? 1u : 0u;

const auto uiResult = ffx::Configure(layerContext, uiInput);
if (uiResult != ffx::ReturnCode::Ok)
{
    std::fprintf(stderr, "Layer UI configuration failed: %u\n", static_cast<unsigned>(uiResult));
    return;
}
```

Set `uiFormat` to the UI image format (`VK_FORMAT_R8G8B8A8_UNORM`, `VK_FORMAT_B8G8R8A8_UNORM`, `VK_FORMAT_A2B10G10R10_UNORM_PACK32`, or `VK_FORMAT_R16G16B16A16_SFLOAT`), and `width` and `height` to the active swapchain extent. Unlike `generatedImage` (consumed by the next present), a non-null `uiImage` remains active across subsequent presents until replaced or cleared; before destroying a UI texture, configure `FFX_API_LAYER_INPUT_UI_VK` with `uiImage = VK_NULL_HANDLE` and wait for GPU copies from prior presents to complete.

### Lifetime and synchronization

`ffxConfigure` copies and publishes CPU metadata before returning; it does not submit GPU work or signal GPU completion.

Do not update input metadata while the Layer is reading it. Serialize Configure/Query calls and completion waits with submissions, presents, configuration, and lifecycle changes.

Before presenting, synchronize writes to application-provided generated and UI images with the Layer's GPU reads. For images produced on the game queue, establish the required memory dependencies. For images produced on another queue, include producer-completion binary semaphore(s) in `VkPresentInfoKHR::pWaitSemaphores`.

No queue-family ownership transfer is required when the producer and game queues belong to the same queue family. For `VK_SHARING_MODE_EXCLUSIVE` images used across different queue families, perform the required release/acquire ownership transfers to the game queue family before Layer access, and back to the producer queue family after the Layer's GPU copies complete and before the producer accesses the images again. The application is responsible for these transfers; a semaphore wait does not transfer queue-family ownership.

Keep application-provided generated/UI images valid and unchanged until the Layer's GPU copies have completed.

The Layer submits copies from application-provided generated and UI images on the game queue before the corresponding `vkQueuePresentKHR` call returns. Before reusing these images, wait for a fence on a game-queue submission issued after that call. Alternatively, call `vkQueueWaitIdle(gameQueue)` and check for `VK_SUCCESS`, noting that this blocks until the entire queue is idle. Serialize these operations with queue submissions, presents, and swapchain lifecycle changes.

The direct-output query acquires a one-shot output for the upcoming present. Submit the NFRU dispatch using the selected output and handle dispatch errors before presenting; do not present an acquired output that NFRU failed to write.

Direct output requires the game and presentation queues to belong to the same queue family, with output writes performed on the game queue.

Include a binary semaphore signaled after the NFRU output writes in `VkPresentInfoKHR::pWaitSemaphores`. An existing present-wait semaphore can be used if it covers those writes.

Query the output for each frame. Keep the swapchain valid and serialize the query, dispatch, configuration changes, present, and swapchain recreation. After recreation, query a new output resource.

### Runtime logging

On Android, read Layer logs in Logcat using the `NGLAYER` tag. `NGLayer_SetLogLevel(int)` accepts `0=Error`, `1=Warning`, `2=Info`, `3=Verbose`, `4=Trace`, and `5=Off`. Use Trace temporarily for per-present diagnostics.

### Troubleshooting

| Symptom | First check |
| --- | --- |
| FI swapchain replacement is inactive | Confirm `VK_LAYER_ARM_NG` was enabled before Vulkan instance creation and pacing-enable Configure succeeded with `pacingEnabled = 1` before device creation, then check swapchain creation logs. |
| Generated-frame presentation is disabled | Confirm FI swapchain replacement is active, frame-generation Configure succeeded with `frameGenerationEnabled = 1`, and the game and presentation queues have distinct handles. |
| Pacing mode or target output rate does not change | Check the Configure return code and `[FISwapchain]` initialization logs. Changes take effect on swapchain recreation. |
| Generated frames repeat rendered frames | For application-owned images, check generated-input Configure success, dimensions, and `src=nfru-interp` logs. For direct output, confirm the query returned `FFX_API_RETURN_OK` with `FFX_API_LAYER_OUTPUT_READY_VK` and NFRU wrote to the returned resource before present. |
| UI is doubled, dark, or missing | Check the selected Configure flags, `uiImage`, `uiFormat`, image dimensions, alpha encoding and `FFX_API_LAYER_INPUT_UI_PREMUL_VK`, and `realFrameHasUi`. Ensure the supplied UI is not already composed into the generated image. |

For NFRU input or image-quality issues, see the [NFRU guide](NFRU.md).

## Limitations

- This guide covers Android (AArch64) only.
- Enabling or disabling the Layer pacing integration at runtime is not supported.
- Game Mode only; supports a single Vulkan instance, physical device, device, and swapchain.
- Each SDK library supports one Layer library.
- The current FI implementation supports at most six swapchain images.
- The presentation surface must support both `VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT` and `VK_IMAGE_USAGE_TRANSFER_DST_BIT`; otherwise swapchain creation falls back to passthrough.
- On active FI swapchain presents, `VkSwapchainPresentFenceInfoEXT` with a non-null fence forces a 1:1 non-interpolated passthrough present for that frame and forwards the fence to the native swapchain present; other `VkPresentInfoKHR::pNext` extension structures are ignored with a one-time warning.

## Integration Checklist

Before completing integration:

- [ ] Confirm the Layer context query returns `FFX_API_RETURN_OK` and a non-null borrowed context.
- [ ] Before device creation, explicitly enable pacing and confirm Configure returns `FFX_API_RETURN_OK`.
- [ ] Confirm the game and presentation queues have distinct `VkQueue` handles and the presentation queue is reserved for the Layer.
- [ ] Confirm the Layer status query reports `recreationState == 1` after creation and recreation.
- [ ] Confirm frame-generation Configure succeeds with `frameGenerationEnabled = 1` after swapchain creation.
- [ ] Configure `realFrameHasUi` according to whether the rendered frame already contains UI.
- [ ] Update application-provided generated/UI images and metadata when the swapchain extent changes.
- [ ] Keep the SDK and Layer loaded while the borrowed context is used, and the Layer loaded until all related Vulkan objects have been destroyed.
