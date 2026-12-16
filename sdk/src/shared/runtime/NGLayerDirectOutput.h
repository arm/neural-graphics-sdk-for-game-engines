/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <FidelityFX/host/backends/vk/ffx_vk.h>

// Requests direct output from the Layer's single active FI swapchain. The Layer
// resolves its own SDK instance and coordinates retirement for this query only;
// returning a resource does NOT grant a lifetime lease or cross-client routing.
// The caller must keep the swapchain alive and serialize query, dispatch, config
// changes and present. Its present wait semaphore must cover all output writes.
//
// The SDK performs a non-blocking GPU-availability check (no GPU wait), selects
// the active slot and arms a one-shot request to skip the FG callback at present.
// CPU lifecycle/SDK locks may contend. Supported only with interpolation on the
// game queue and presentation in the game queue family.
//
// On success, discard previous contents (FFX_RESOURCE_FLAGS_UNDEFINED), perform a
// full-image write and leave the output in its returned resource state. A failed
// SDK query disarms the upcoming direct request; supply the local generated image
// through the normal callback instead. Output is zeroed on failure.
//
// expectedWidth/expectedHeight must match the active FI output. A mismatch can
// occur while the application and layer observe different sides of a resize;
// the request is rejected before it is armed so the caller can use its local
// output instead of recording writes into an obsolete swapchain image.
//
// FFX_OK: output returned and armed.
// FFX_ERROR_RESOURCE_BUSY: previous GPU consumer has not completed.
// FFX_ERROR_INVALID_ARGUMENT: null output, no active FI, disabled or unsupported.
// Other errors, including FFX_ERROR_BACKEND_API_ERROR, must not become fallback.
// A null output is rejected before querying the SDK and does not disarm a request.
// Zero dimensions disarm without a GPU query and return INVALID_ARGUMENT.
// Resolve only "NGLayer_GetDirectInterpolationOutputV2" for dimension-aware calls.
using PFN_NGLayerGetDirectInterpolationOutputV2 = FfxErrorCode (*)(uint32_t expectedWidth, uint32_t expectedHeight, FfxResource* output);

// Retained one-argument ABI: always zeroes non-null output, disarms any pending
// request and returns INVALID_ARGUMENT. Null output leaves pending state alone.
using PFN_NGLayerGetDirectInterpolationOutput = FfxErrorCode (*)(FfxResource* output);
