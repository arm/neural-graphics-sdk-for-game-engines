<!--
/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */
-->

# Migration from release 1.1.1

## Common changes since 1.1.1

- **Distinct packed 10-bit surface formats:** `FFX_API_SURFACE_FORMAT_B10G10R10A2_UNORM` and `FFX_SURFACE_FORMAT_B10G10R10A2_UNORM` are appended without changing existing enum values or ABI. They map to `VK_FORMAT_A2R10G10B10_UNORM_PACK32`, which previously returned `UNKNOWN`; the existing `R10G10B10A2_UNORM` continues to map to `VK_FORMAT_A2B10G10R10_UNORM_PACK32`. Vulkan image-view/UAV mappings, dataset capture, and packed 10-bit swapchain EXR dumps preserve the distinct R/B bit positions. Both formats occupy four bytes per pixel and are non-sRGB UNORM formats. This addition does not enable packed 10-bit NFRU/Optical Flow inputs or perform HDR tone mapping; applications remain responsible for the color domain, transfer encoding, and color space.

- **Optional compute shader stages:** SDK libraries previously included both
  variants of selectable stages. Now the default build and prebuilt libraries
  include only the fragment variants of those stages. To keep using existing
  compute flags, rebuild with the [corresponding CMake options](user_guide.md#optional-shader-stages)
  and link or deploy that SDK. A flag that requests an omitted compute stage
  fails context creation with `FFX_API_RETURN_ERROR_PARAMETER` (host:
  `FFX_ERROR_INVALID_ARGUMENT`), without falling back to fragment.
  When Frame Interpolation debug view is omitted, its compute selection bit
  is ignored, so `ALL_STAGES_COMPUTE` remains usable with compute stages
  enabled. Requests to draw the omitted FI debug view are ignored with one
  warning per context; normal frame generation continues. Unrelated errors
  are still returned, and NSS debug-view rejection is unchanged.
  The flag values, public ABI, and required compute passes have not changed.
  NSS dataset replay now stops if context creation fails. Use `NSS_ENABLE=0`
  for input-only playback without upscaled EXRs. Realtime fallback is unchanged.

- **FFX API descriptor chains:** `ffxCreateContext`, `ffxConfigure`, `ffxQuery`, and `ffxDispatch` now reject cyclic chains, chains longer than 64 structures including the root, and repeated version overrides with `FFX_API_RETURN_ERROR_PARAMETER` in all builds. Previously there was no chain-length limit, and provider selection used the first version override. Repeated or conflicting backend descriptors in a create chain return `FFX_API_RETURN_ERROR` before provider selection. Terminate each chain with null, keep it within the limit, and provide at most one version override and one backend descriptor.
- **SDK build directories:** `build.py` uses one shared Visual Studio tree at `build` on Windows, forwarding the selected Debug, Release, or RelWithDebInfo configuration to `cmake --build build --config <Config>`. Linux and Android native and Docker CMake trees use `build_<target-os>_<target-architecture>/<Config>` (for example, `build_linux_x64/Release`). Existing trees are not migrated automatically. If `build` contains older per-configuration Visual Studio projects, rename it before the first build; leave other legacy trees in place, rerun the build command, and update local IDE or script paths. SDK artifact names and package layout are unchanged.

- **Configurable SDK output root (`FFX_OUTPUT_ROOT`):** CMake now provides `FFX_OUTPUT_ROOT` (defaulting to `<repo>/bin`) to redirect `ngsdk_<platform>`, `ffx_sdk/<platform>/*`, and `VkLayer_arm_NG` + manifest staging. Standalone `layer/` and `samples/` builds also honor `-DFFX_OUTPUT_ROOT=<path>`. Distinct build configurations built side by side require separate `FFX_OUTPUT_ROOT` directories because `NGLayer` and Android `ngsdk_<platform>` do not use per-configuration filename suffixes.

- **Optional build-time stripping of NSS and NFRU debug views:** New CMake options `NSS_ENABLE_DEBUG_VIEW` and `FRAMEINTERPOLATION_ENABLE_DEBUG_VIEW` (both `ON` by default) allow excluding the compute and fragment debug-view shaders, permutation headers, and pipeline creation from production builds. Public C/C++ ABI descriptors, flags, and GPU `std140` constant-buffer layouts remain unchanged. With NSS debug view disabled, `ffxDispatch` rejects `FFX_API_NSS_DISPATCH_FLAG_DRAW_DEBUG_VIEW` with `FFX_API_RETURN_ERROR_PARAMETER`, and `ffxNssContextDispatch` returns `FFX_ERROR_INVALID_ARGUMENT`, both emitting an error diagnostic.
  With FI debug view disabled, `ffxConfigure` and `ffxFrameInterpolationDispatch`
  now ignore their debug draw flags instead of returning an error. They emit
  one warning per context and continue normal processing without modifying
  caller descriptors. Repeated requests, other logs, and successful calls do
  not reset the warning state. Other API and host errors remain unchanged.
  The `.debug-views` archive sidecars and sample compile-time debug-view
  gating have been removed. Samples now rely on SDK runtime diagnostics;
  custom archives no longer need accompanying debug-view metadata.

- **Modular dataset validation, integration debug, and agent workflows:** Dataset validation is now split into focused `tools/dataset_validator/validate_dataset.py` subcommands (`spec-check`, `jitter`, `exposure`, `motion`, `depth`, `optical-flow`, `plan-variants`), retiring standalone `tools/jitter_analysis/` and `tools/nss_integration_debug/`. Atomic checks, replay, and video generation write structured JSON manifests/reports alongside concise Markdown summaries under `agents_output/`, while end-to-end orchestration and HTML report generation move to `tools/integration_debug/run_integration_debug.py` and `tools/integration_debug/generate_html_report.py` (consolidating stage summaries, cascade parameter resolution, sampled Depth EXR visual previews, motion-vector precision metrics, post-unjitter static-edge stability, jitter scatter SVG + comparison MP4s, Karis exposure histograms, optical-flow pairing PSNR charts, and interactive variant comparisons in `<workspace>/index.html`, with opt-in `--replay` for GPU variant replay and MP4 encoding). Supported nested optical-flow method lanes no longer produce false directory-exclusion findings; genuine exclusions and orphan errors remain. Malformed optional `MotionVectorScale` values fail preflight (`metadata.motion_vector_scale.invalid`, exit code `1`). Public `.agents/skills/` workflows are correspondingly refactored into modular skills (`sdk-validation`, `sdk-samples`, `dataset-replay`, `dataset-spec-check`, `video-generation`, `jitter-analysis`, `exposure-analysis`, `motion-analysis`, `depth-analysis`, `optical-flow-analysis`, and `dataset-integration-debug`), removing `sdk-build`.

- **Optional SDK logging sink:** `FFX_ENABLE_SPDLOG` defaults to `ON`, preserving stderr and Android Logcat output. With `-DFFX_ENABLE_SPDLOG=OFF`, the SDK neither builds nor links its bundled spdlog and fmt. Hosts must install a message callback to receive diagnostics on that channel; messages without a callback are not redirected. `FFX_SDK_LOG_LEVEL` and the Android `debug.arm.logging.level` property affect only the built-in sink and have no effect when it is disabled. When replacing prebuilt archives for standalone samples, keep the `ffx_logging` archive and its `.spdlog` marker together, then reconfigure the sample build.

- **Precompiled Vulkan shader specialization:** NSS jitter, LDR and exposure
  texture selection, and frame-interpolation motion-vector jitter cancellation,
  are no longer separate entries in the shared shader-blob permutation tables.
  Their SPIR-V specialization constants default to zero. Custom Vulkan backends
  using these blobs must use `permutationOptions` from the pipeline-creation
  callback to supply 32-bit `0` or `1` values through `VkSpecializationInfo`
  for the applicable shader stage. For `FFX_EFFECT_NSS`, SpecIds 0, 1 and 2
  correspond to `NSS_SHADER_PERMUTATION_JITTER_MOTION_VECTORS` (bit 15),
  `NSS_SHADER_PERMUTATION_LDR_MODE` (bit 14), and
  `NSS_SHADER_PERMUTATION_EXPOSURE_TEXTURE` (bit 6), respectively. For
  `ARM_EFFECT_FRAMEINTERPOLATION`, SpecId 0 corresponds to
  `FRAMEINTERPOLATION_SHADER_PERMUTATION_JITTER_MOTION_VECTORS` (bit 1).
  These IDs are independent per effect. The source release provides the
  authoritative `(SpecId, permutation flag)` arrays in
  `sdk/src/components/nss/ffx_nss_shader_specialization_bindings.h` and
  `sdk/src/components/frameinterpolation/ffx_frameinterpolation_shader_specialization_bindings.h`;
  custom C++ backends can reuse them rather than duplicating the mapping.
  Apply the values to compute and fragment pipelines; the built-in Vulkan
  backend already does so. NSS pre/post-process shaders retain their exposure
  descriptor in scalar mode, where the component binds the already-registered
  input color image to the unused descriptor. Custom shader builds may instead
  define the original shader macros explicitly to retain compile-time variants.

- **Dataset replay workflow:** Validation-driven replay locks confirmed motion,
  depth/matrix and jitter settings instead of adding an unconditional jitter
  sweep. Update scripts to read `results/replay-manifest.json` and the
  `reports/spec-check.json`, `reports/variant-plan.json`, and
  `reports/post-validation.json` reports within a shared dataset workspace;
  videos remain in `videos/`. An explicit `--jitter-scale` without values still
  requests all four signs. Both samples accept an explicit `ReverseZ` config
  override for the effective SDK depth-inverted state, independently of
  `FlipDepth`, which applies `1.0 - depth` to uploaded pixels. Without that
  override, the legacy `sequence.ReverseZ XOR FlipDepth` behavior is preserved.
  They read optional sequence `MotionVectorsJitterCancellation` (legacy default
  `false`) with a boolean config override. NFRU frames without
  `MotionVectorScale` now use `[-renderWidth, -renderHeight]` instead of zero
  motion scaling; config scales remain multipliers. Rebuild samples before
  using these overrides.

- **Offscreen dataset replay:** The replay runner now launches NSS/NFRU with
  `--offscreen` instead of a desktop window. Linux replay no longer requires
  X11/`DISPLAY` or `VK_EXT_headless_surface`; the default D2D sample build is
  sufficient. Rebuild older sample binaries to pick up `--offscreen` support.

# Migration from release 1.1.0

This note describes changes since the [public GitHub v1.1.0 release](https://github.com/arm/neural-graphics-sdk-for-game-engines/releases/tag/v1.1.0). It covers breaking source/ABI changes and material changes to documented API behavior. Rebuild the SDK, applications, and custom backends together; the affected public structures and callback tables are not binary-compatible with v1.1.0.

## NSS

- **NSS flags and defaults:** Replace `FFX_API_NSS_CONTEXT_FLAG_HIGH_DYNAMIC_RANGE` / `FFX_NSS_CONTEXT_FLAG_HIGH_DYNAMIC_RANGE` with `*_LOW_DYNAMIC_RANGE`. In the current API, unset selects HDR and set selects LDR; v1.1.0 used the opposite selection. Replace `*_ALLOW_16BIT` with `*_DISABLE_16BIT`: the bit now has the opposite meaning, and FP16 is used by default when the backend reports hardware support. `fp16Supported` reports physical-device support, not whether optional features were enabled on an externally created Vulkan device. Applications using the FP16 default must enable `shaderFloat16` and the required 16-bit storage features (`storageBuffer16BitAccess` and `uniformAndStorageBuffer16BitAccess`) when creating `VkDevice`; set `*_DISABLE_16BIT` to force FP32 when those features are not enabled. Replace `*_PRE_PROCESS_FRAGMENT` and `*_POST_PROCESS_FRAGMENT` with `*_PRE_PROCESS_COMPUTE` and `*_POST_PROCESS_COMPUTE`; unset now selects fragment jobs. Update both flag names and any persisted flag masks. The `QUANTIZED` flag remains unchanged. The NSS sample argument `NSS_USE_FRAGMENT` was renamed to `NSS_USE_COMPUTE` with inverted values: map `NSS_USE_FRAGMENT=0` (compute) to `NSS_USE_COMPUTE=1`, and `NSS_USE_FRAGMENT=1` (fragment) to `NSS_USE_COMPUTE=0`.

- **NSS exposure and dispatch structures:** `exposureTexture` was added to `ffxApiDispatchDescNss` and `FfxNssDispatchDescription`. Set `FFX_API_NSS_CONTEXT_FLAG_EXPOSURE_TEXTURE` or `FFX_NSS_CONTEXT_FLAG_EXPOSURE_TEXTURE` and provide the documented 1x1 resource to use it; otherwise use the scalar exposure value. Recompile callers and zero-initialize updated descriptors.

- **NSS pipeline-stage queries:** `ffxNssGetPipelineStageInfo` and the corresponding public API pipeline-stage query descriptor were removed; use the current compute flags/defaults to select a path rather than the removed queries.

## NFRU

- **NFRU and optical-flow job selection:** The NFRU `*_FRAGMENT` stage flags and `ALL_STAGES_FRAGMENT` were replaced by `*_COMPUTE` flags. In v1.1.0, `ALL_STAGES_COMPUTE` was zero and zero selected compute; now `ALL_STAGES_COMPUTE` is the combined compute mask and zero selects the default fragment path. Old numeric masks can therefore select the opposite path. The default NFRU fragment path requires a graphics-pipeline callback. A compute-only backend must select compute for every selectable stage and use a resolution plan that does not require fixed fragment downsampling.

- **Motion hints now require opt-in:** The public v1.1.0 frame-generation and host Optical Flow APIs had hint-stage selectors but no separate hint-enable flag. The current implementation disables motion hints by default. To retain hint generation, set the new `FFX_API_FG_CONTEXT_FLAG_ENABLE_MV_HINTS` for frame generation or `FFX_OPTICALFLOW_ENABLE_MV_HINTS` for the host Optical Flow API. With hints enabled, an old set `MV_HINTS_FRAGMENT` selector maps to the fragment default (leave the corresponding `MV_HINTS_COMPUTE` selector unset); an old unset fragment selector maps to setting the compute selector. The host selector is named `FFX_OPTICALFLOW_ENABLE_MV_HINTS_COMPUTE`. Enabling only the compute selector does not enable hints.

- **Vulkan path features:** The default fragment warp and preprocess path requires `fragmentStoresAndAtomics` to be physically supported and enabled when creating `VkDevice`. If unsupported, use a library built with `FRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES=ON` and set both `FFX_API_FG_CONTEXT_FLAG_WARP_COMPUTE` and `FFX_API_FG_CONTEXT_FLAG_PRE_PROCESS_COMPUTE`; setting only one still selects a fragment path. Compute NSS postprocess requires physical R11G11B10 storage-image support and enabled `shaderStorageImageExtendedFormats`, whether or not debug view is built.

- **Backend capability and Vulkan wrapper layouts:** `FfxDeviceCapabilities` adds `fragmentStoresAndAtomicsSupported` and `r11g11b10StorageImageSupported` in existing padding without changing its size or the offsets of the later fields. Custom backend callbacks must populate both values to describe physical support; a zero-initialized capability structure may now reject an otherwise selectable path. The Vulkan wrapper appends `vkGetPhysicalDeviceFormatProperties` to `VkFunctionTable`; rebuild any downstream code that directly includes or depends on this helper table.

- **NFRU FP16 device features:** NFRU now selects FP16 shader permutations when `fp16Supported` reports physical-device support. Vulkan applications must enable `shaderFloat16`, `storageBuffer16BitAccess`, and `uniformAndStorageBuffer16BitAccess` when creating `VkDevice`; the backend cannot inspect enabled features on an externally created device, and NFRU has no context flag to force FP32.

- **Motion/depth descriptors and coordinate contracts:** `mvDepthSize` was added to `ffxApiCreateContextDescFrameGeneration`, `FfxFrameInterpolationContextDescription`, and `FfxOpticalFlowContextDescription`. Initialize it to the shared motion-vector/depth dimensions; for frame generation and frame interpolation, `{0, 0}` retains the documented render-size default. Frame-generation and frame-interpolation `displaySize`, `renderSize`/`maxRenderSize`, resolved `mvDepthSize`, and derived/aligned NFRU lanes must fit the positive signed 32-bit shader-coordinate range; context creation rejects out-of-range dimensions before resource creation. `mvSimilarityRelativeThreshold` was added to the NFRU prepare descriptors; values `<= 0` use the `0.002` default, while NaN and infinities now return `FFX_ERROR_INVALID_ARGUMENT`. The fallback values for the existing similarity thresholds changed from `0.3` / `1.0` to `0.25` / `0.125`; set explicit values to preserve prior tuning. `jitterOffset` is a render-pixel sample-position offset, opposite in sign to rasterized image displacement; `motionVectorScale` maps vectors to `mvDepthSize` pixels, and NFRU's view-projection matrix must be unjittered. Only one prepared frame may be pending per context; dispatch it before preparing another.

- **Optical Flow dimension validation:** In the host Optical Flow API, `{0, 0}` uses `maxRenderSize` for the depth/motion input size. Partial-zero input dimensions, and `resolution` or `maxRenderSize` dimensions outside the positive signed 32-bit shader-coordinate range, now return `FFX_ERROR_INVALID_ARGUMENT` before lane derivation. When motion hints are enabled, current `depth` must match the input size; previous `depthTm1` must match either the input size or resolved lane. Dispatch rejects mismatches before registering resources or scheduling GPU work. The returned `depthTm1` and `depthTm1Next` shared-resource descriptions use the resolved lane dimensions.

- **Frame-interpolation dispatch structure:** `opticalFlowSceneChangeDetection` was removed from `FfxFrameInterpolationDispatchDescription`. Recompile callers, zero-initialize the updated descriptor, and remove the deleted field from initializers.

- **Frame-interpolation entry points and queries:** Rename `ffxFrameInterpolationDispatchDownsampleColour` to `ffxFrameInterpolationDispatchDownsampleOfColour`, `ffxFrameInterpolationGetRequiresColourDownsample` to `ffxFrameInterpolationGetRequiresOfColourDownsample`, and `ffxFrameInterpolationGetDownsampledColourP1/M1` to `ffxFrameInterpolationGetDownsampledOfColourP1/M1`. `ffxFrameInterpolationGetPipelineStageInfo` and the corresponding public API pipeline-stage query descriptor were removed; use the current compute flags/defaults to select a path rather than the removed queries. `FfxFrameInterpolationPass` values were expanded and renumbered (including removal of `FFX_FRAMEINTERPOLATION_PASS_FILL_HOLES_TP1`); do not persist or exchange their old numeric values. The frame-interpolation version macros changed from `0.1` to `1.0`.

## Common changes

- **Dataset Capture configuration (new after public v1.1.0):** Dataset capture was not part of the public v1.1.0 release. In this unreleased integration, capture is enabled by default. The integration is controlled by `FFX_CAPTURE_ENABLED`; `FFX_CAPTURE_ENABLED=OFF` removes capture support, including programmatic capture descriptors, while `FFX_CAPTURE_ENABLED=ON` retains both the API and runtime environment/property polling. Environment/property polling requires a complete request, including `CONFIG_REVISION`/`revision`, to be published before context creation; use the programmatic API when configuration must be supplied after startup. API BEGIN output directories are limited to 512 bytes and overlong values return `FFX_API_RETURN_ERROR_PARAMETER`. Android capture uses `debug.ngsdk.nss.*` / `debug.ngsdk.nfru.*`, desktop staging uses `NGSDK_CAPTURE_POOL_HOST_VISIBLE_RATIO`, Android staging uses `debug.ngsdk.pool_ratio`, desktop performance uses `NGSDK_CAPTURE_PERFORMANCE`, and Android performance uses `debug.ngsdk.capture.perf`.

- **Shared ABI and backend interfaces:** `FfxApiResourceDescription` no longer has `batchSize` or `shapeSize`. `FfxApiEffectMemoryUsage` and `FfxEffectMemoryUsage` gained `textureUsageInBytes`, `bufferUsageInBytes`, `tensorUsageInBytes`, and `dataGraphUsageInBytes` before `aliasableUsageInBytes`, changing the structure size and field offsets. `FfxInterface` gained `fpGetBackendGpuMemoryUsage`; `FfxBackendMessage` was replaced by `FfxLogMessageCallback(FfxMsgType, const char*)`. The Vulkan `VkFunctionTable` gained `vkCmdClearDepthStencilImage`. `FFX_PI` and `FFX_EPSILON` changed from `const float` objects to macros; callers must not rely on their address or object identity. Rebuild custom backends and update callback signatures, table initialization, structure access, and any serialized layouts.

- **Effect identifiers:** Numeric IDs changed for `FFX_EFFECT_NSS` (22 to 21), `ARM_EFFECT_FRAMEINTERPOLATION` (23 to 22), and `ARM_EFFECT_OPTICALFLOW` (25 to 24). Update stored IDs and recompile consumers that use these enums.

- **C++ configure helper:** The no-context `ffx::Configure(desc...)` overload was removed. Use `ffx::Configure(context, desc...)` for context-scoped configuration; for global descriptors, call `ffxConfigure(nullptr, ...)` directly when that descriptor permits a null context.
