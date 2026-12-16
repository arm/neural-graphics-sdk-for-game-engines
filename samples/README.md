# Sample Code for Neural Graphics SDK for Game Engines

This directory contains the sample applications for the Neural Graphics SDK for Game Engines. The samples demonstrate how to integrate and use the SDK's neural rendering components in a real Vulkan application.

The sample code is derived from the [Khronos Vulkan Samples](https://github.com/KhronosGroup/Vulkan-Samples) project (commit `b9961792`) and currently includes the **NSS** (Neural Super Sampling) and **NFRU** (Neural Frame Rate Upscaling) samples.

## Table of Contents

- [Sample Code for Neural Graphics SDK for Game Engines](#sample-code-for-neural-graphics-sdk-for-game-engines)
  - [Table of Contents](#table-of-contents)
  - [Samples Overview](#samples-overview)
  - [Prerequisites](#prerequisites)
  - [Fetch Sample Dependencies](#fetch-sample-dependencies)
  - [Build the Samples](#build-the-samples)
    - [Windows](#windows)
    - [Linux x64](#linux-x64)
    - [Android](#android)
  - [Vulkan Emulation Layer Setup](#vulkan-emulation-layer-setup)
  - [Run the Samples](#run-the-samples)
    - [Windows](#windows-1)
    - [Linux](#linux)
    - [Android](#android-1)
  - [First-Launch Verification](#first-launch-verification)
  - [Command Line Options](#command-line-options)
    - [General options](#general-options)
    - [NSS-specific arguments (via `--app-arg`)](#nss-specific-arguments-via---app-arg)
    - [NFRU-specific arguments (via `--app-arg`)](#nfru-specific-arguments-via---app-arg)
  - [Dataset Replay Config](#dataset-replay-config)
    - [NSS Config](#nss-config)
    - [NFRU Config](#nfru-config)
  - [Command Line Options Example Commands](#command-line-options-example-commands)
  - [NSS Sample Details](#nss-sample-details)
    - [Overview](#overview)
    - [UI controls - display modes](#ui-controls---display-modes)
    - [NSS sample UI panel](#nss-sample-ui-panel)
  - [NFRU Sample Details](#nfru-sample-details)
    - [Overview](#overview-1)
    - [NFRU sample UI panel](#nfru-sample-ui-panel)
  - [RenderDoc Capture](#renderdoc-capture)
    - [Windows and Linux](#windows-and-linux)
    - [Android](#android-2)

---

## Samples Overview

| Sample | Component | Description | Source |
|--------|-----------|-------------|--------|
| **NSS** | Neural Super Sampling | Renders a Sponza scene or replays EXR datasets at a lower resolution and upscales to the display resolution using NSS. Demonstrates context creation, per-frame dispatch, jitter, motion vectors, history management, and the debug view. | `src/nss/` |
| **NFRU** | Neural Frame Rate Upscaling | Renders a Sponza scene or replays an EXR dataset, then uses NFRU to generate interpolated frames between consecutive rendered frames. Demonstrates context creation, frame-generation dispatch, history management, and the debug view. | `src/nfru/` |

---

## Prerequisites

| Requirement | Version |
|-------------|---------|
| CMake | See [Compatibility Matrix - Build Tool Versions](../docs/compatibility_matrix.md#build-tool-versions). |
| Python | See [Compatibility Matrix - Build Tool Versions](../docs/compatibility_matrix.md#build-tool-versions). |
| Vulkan SDK | See [Compatibility Matrix - Build Tool Versions](../docs/compatibility_matrix.md#build-tool-versions); [download from LunarG](https://www.lunarg.com/vulkan-sdk/). |
| **Windows only** | Visual Studio 2019 or higher |
| **Linux only** | C++20 compiler; install system packages: `cmake g++ xorg-dev libglu1-mesa-dev libwayland-dev libxkbcommon-dev` |
| **Android only** | Android Studio 2024.2.1+ (recommended), Android NDK (see [Compatibility Matrix - Build Tool Versions](../docs/compatibility_matrix.md#build-tool-versions)), Android SDK, JDK 21 |

> The samples also inherit all SDK prerequisites. See [User Guide - Before you begin](../docs/user_guide.md#before-you-begin).

---

## Fetch Sample Dependencies

The sample third-party repositories and large asset payloads are fetched by the platform script below.

The fetch scripts use partial clone and sparse checkout by default, so they only materialize the files needed by the sample build (including only `assets/fonts` and `assets/scenes/sponza` from the upstream asset repository).

**Windows:**

```powershell
powershell -ExecutionPolicy Bypass -File samples/scripts/fetch_sample_dependencies.ps1
```

**Linux:**

```bash
bash samples/scripts/fetch_sample_dependencies.sh
```

For source-only analysis such as Black Duck CI, the Linux script accepts
`--skip-assets` to fetch the third-party libraries without downloading sample
assets. Omit this option when preparing to run the samples.

---

## Build the Samples

After fetching the sample dependencies, build the SDK and the samples together using the `build.py` script at the repository root with `--build-samples`.

Check readiness first without configuring, building, cleaning, or downloading:

```bash
python build.py --check-env -b vk_windows_x64 --build-samples
python build.py --check-env -b vk_android_arm --build-samples
```

Use the backend you intend to build. Normal builds run the same preflight
automatically. It checks CMake, Ninja where required, fetched sample dependency
directories and their required sparse-checkout paths, and SDK Git LFS payloads;
Android samples also check the NDK
toolchain and Java/javac (JDK 21 or later) under `JAVA_HOME`. Error messages show
the matching PowerShell or Bash setup/fetch commands. SDK-only builds do not
check sample dependencies or Java.

For a prepared Docker image, add `--docker --check-env` to check the container
instead of host tools. This mounts the checkout read-only and does not build or
pull an image. See [Environment preflight](../docs/user_guide.md#environment-preflight)
for the check scope and remaining build/runtime prerequisites.

The samples use fragment stages by default. For `NSS_USE_COMPUTE=1` or an
`NSS_FLAGS` override containing compute flags, build with
`-DNSS_ENABLE_COMPUTE_JOB_STAGES=ON`. For `NFRU_USE_FRAGMENT=0`, use
`-DFRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES=ON`. If motion-vector hints are
enabled, add `-DOPTICALFLOW_ENABLE_COMPUTE_JOB_STAGES=ON`. Pass the required
options via `--cmake-args` as shown in the [SDK guide](../docs/user_guide.md#optional-shader-stages).
Replay and integration-debug tools that accept `--use-compute` use the same
sample binary and require the corresponding compute-enabled build.

`--app-arg NSS_COMPACT_INPUTS=1` opts into fused fragment preparation/scatter for
NSS Mid/Low quality; it is disabled by default. See the [NSS compact-input
requirements](../docs/NSS/NSS.md) before enabling it. An explicit `NSS_FLAGS`
override takes precedence over this switch.

### Windows

```powershell
python build.py --clean -t Debug -b vk_windows_x64 --build-samples
```

### Linux x64

```bash
# Headless / Direct-to-Display (default)
python build.py -t Release -b vk_linux_x64 --build-samples

# Desktop with X11 (XCB) window
python build.py -t Release -b vk_linux_x64 --build-samples --cmake-args="-DVKB_WSI_SELECTION=XCB"

# Desktop with Wayland window
python build.py -t Release -b vk_linux_x64 --build-samples --cmake-args="-DVKB_WSI_SELECTION=WAYLAND"
```

> `VKB_WSI_SELECTION` also accepts `XLIB` (X11). Without `--cmake-args`, the build defaults to Direct-to-Display (`D2D`), which needs no desktop windowing libraries and can also be run headless (see [Run the Samples](#run-the-samples)).

### Android

On Windows PowerShell:

```powershell
# Set environment variables
$env:JAVA_HOME = "path\to\jdk21"
$env:NDK_ROOT  = "path\to\ndk"

python build.py --clean -t Release -b vk_android_arm --build-samples
```

On Linux:

```bash
python build.py --docker -t Release -b vk_android_arm --android-api 33 --build-samples
```

> On Android the build produces an APK at `samples/build/android_gradle/app/build/outputs/apk/release/vulkan_samples-release.apk`.

---

## Vulkan Emulation Layer Setup

The SDK requires Arm Vulkan ML extensions (`VK_ARM_tensors`, `VK_ARM_data_graph`). On desktop machines without Arm Neural Accelerator hardware, you must enable the [Vulkan ML Emulation Layer](https://github.com/arm/ai-ml-sdk-for-vulkan) before running any sample.

The samples request Vulkan 1.4, and NFRU additionally requests
`VK_ARM_data_graph_optical_flow`. Check the selected device, enabled features,
and compatible emulation-layer version in the
[compatibility matrix](../docs/compatibility_matrix.md); having a Vulkan SDK
installed does not establish runtime support.

Follow the [User Guide - ML Emulation Layer for Vulkan](../docs/user_guide.md#ml-emulation-layer-for-vulkan) to download and configure the layer. The guide covers the repository downloader, Vulkan Configurator, environment variables, and layer ordering. The emulation layer must be configured before running a desktop sample.

---

## Run the Samples

Run from the repository root.

### Windows

```powershell
.\build\samples\app\bin\debug\AMD64\vulkan_samples.exe sample nss
```

For release builds, use `build\samples\app\bin\release\AMD64\vulkan_samples.exe`.

### Linux

**Interactive (desktop, requires an XCB/XLIB/WAYLAND build):**

```bash
./build_linux_x64/Release/samples/app/bin/Release/x86_64/vulkan_samples sample nss
```

**Headless (no display required, default build):**

```bash
./build_linux_x64/Release/samples/app/bin/Release/x86_64/vulkan_samples \
    sample nss --headless-surface --hideui
```

> On desktop, remember to configure the emulation layer as described in the [User Guide - ML Emulation Layer for Vulkan](../docs/user_guide.md#ml-emulation-layer-for-vulkan) before running.

### Android

**Step 1 - Install the APK:**

```bash
adb install samples/build/android_gradle/app/build/outputs/apk/release/vulkan_samples-release.apk
```

**Step 2 - Push assets and shaders** (required if no device was connected during the build):

```bash
adb push samples/assets/scenes/sponza \
    /sdcard/Android/data/com.khronos.vulkan_samples/files/assets/scenes/sponza

adb push samples/assets/fonts \
    /sdcard/Android/data/com.khronos.vulkan_samples/files/assets/fonts

adb push samples/shaders \
    /sdcard/Android/data/com.khronos.vulkan_samples/files/shaders

adb shell "chmod -R 777 /sdcard/Android/data/com.khronos.vulkan_samples/files/assets"
adb shell "chmod -R 777 /sdcard/Android/data/com.khronos.vulkan_samples/files/shaders"
```

**Step 3 - Launch the NSS sample:**

```bash
adb shell am start-activity \
    -n com.khronos.vulkan_samples/com.khronos.vulkan_samples.SampleLauncherActivity \
    -e sample nss
```

---

## First-Launch Verification

Use the references below to confirm your first NSS sample run succeeded.

### Reference Screenshots

**Expected NSS Sponza output** (`1280x720`, 2x upscale from `640x360`, captured with `--offscreen --hideui --screenshot 10`):

![Expected NSS Sponza output](../docs/images/nss_sample_sponza_output.jpg)

**Expected NSS Debug View 4x4 overview** (captured with `--app-arg NSS_DEBUG_VIEW_MODE=0`, requires `NSS_ENABLE_DEBUG_VIEW=ON`):

![Expected NSS Debug View 4x4 overview](../docs/images/nss_sample_debug_overview.jpg)

> *Attribution:* The screenshots above are rendered NSS sample outputs of the Sponza scene from [KhronosGroup/Vulkan-Samples-Assets](https://github.com/KhronosGroup/Vulkan-Samples-Assets) (originally from Morgan McGuire's [Computer Graphics Archive](https://casual-effects.com/data), converted to glTF with ASTC `.ktx` textures), licensed under [CC BY 3.0](https://creativecommons.org/licenses/by/3.0/).

### Healthy Startup and Shutdown Console Log

Run with `FFX_SDK_LOG_LEVEL=info` to see SDK version and context-creation diagnostics alongside sample logs. A healthy offscreen run on desktop with the ML Emulation Layer produces output similar to:

```text
[info] Logger initialized
[info] Initializing Vulkan sample
...
[NG][I] Negotiated loader-layer interface version=2
[info] Found GPU: NVIDIA GeForce RTX 4070
[info] Selected GPU: NVIDIA GeForce RTX 4070
...
[info] === Resolution Configuration ===
[info]   Display (high-res): 1280x720
[info]   Render (low-res):   640x360
[info]   Scale factor:       2.00x
[info]   Mipmap LOD bias:    -1.00
[info] NSS context: motionVectorsJitterCancellation=false, depthInverted=true
[FFX][SDK] info: event=versions sdk_version=1.1.1
[FFX][NSS] info: event=versions nss_version=1.0.1
[FFX][NSS] info: ctx_id=1 dispatch_id=0 event=context_create render=640x360 upscale=1280x720 display=1280x720 scale=2.0000x2.0000 quality=Balanced context_flags=0x00000005 pipeline_flags=0x00001423 preprocess=fragment postprocess=fragment history=external depth_scatter=160x90 data_graph=320x184 dynamic_lut=0 lut=0x0 disocclusion_mask=1 compute_tensor=1 fragment_tensor=0
[info] NSS Context created successfully!
[info] NSS_VRAM_USAGE(bytes) event=context_created total_usage=7261696 texture_usage=925696 buffer_usage=153600 tensor_usage=1000960 data_graph_usage=5181440 aliasable_usage=0
[info] NSS_VRAM_USAGE(bytes) event=first_dispatch total_usage=7261696 texture_usage=925696 buffer_usage=153600 tensor_usage=1000960 data_graph_usage=5181440 aliasable_usage=0
...
[info] GPU work completed, safe to destroy resources
[FFX][NSS] info: ctx_id=1 dispatch_id=16 event=context_destroy
[info] NSS Context destroyed
[info] Total device memory leaked: 0 bytes.
```

Key indicators of a healthy run:
- `NSS Context created successfully!` appears with no `[error]` or `VK_ERROR_*` lines.
- `event=context_create` confirms the expected `render`, `upscale`, `scale`, and `quality` settings.
- Clean exit logs `GPU work completed, safe to destroy resources`, `NSS Context destroyed`, and `Total device memory leaked: 0 bytes.`.

---

## Command Line Options

### General options

| Option | Description | Example |
|---------|-------------|---------|
| `--width <pixels>` | Window/surface width | `--width 1920` |
| `--height <pixels>` | Window/surface height | `--height 1080` |
| `--hideui` | Hide the on-screen UI | `--hideui` |
| `--always-render` | Desktop windowed runs: continue rendering when the window is not focused | `--always-render` |
| `--headless-surface` | Create a headless Vulkan surface and swapchain using `VK_EXT_headless_surface` | `--headless-surface` |
| `--offscreen` | Render without a display, Vulkan surface or swapchain | `--offscreen` |
| `--stop-after-frame <n>` | Automatically stop after frame N | `--stop-after-frame 300` |
| `--renderdoc-frame <n>` | Capture one counted sample frame with RenderDoc; requires the opt-in Windows/Linux build (see [RenderDoc Capture](#renderdoc-capture)) | `--renderdoc-frame 10` |
| `--force-close` | Windows only: suppress the final `Press return to continue` prompt on non-success exit. Omit on Linux and Android. | `--force-close` |
| `--log-file <path>` | Write runtime logs to a file; an existing log is truncated | `--log-file sample-run.log` |
| `--app-arg <KEY=VALUE>` | Forward sample-specific arguments (may be repeated or comma-separated) | `--app-arg NSS_ENABLE=1` |

Offscreen rendering preserves positive requested dimensions, including sizes
below the window minimum of 420 by 320 pixels, regardless of option order.
The extent must fit the selected device's image, framebuffer, and viewport
limits. Other window modes retain their minimum-size clamps. Width and height
must be unsigned decimal values representable by `uint32_t`; zero dimensions
are rejected in offscreen mode.

Automatic GPU selection prefers a compatible discrete GPU, then another
compatible device. Candidates must provide a nonempty queue family supporting
both graphics and compute (required by the device's internal command pool), presentation
support when a surface is used, the sample's Vulkan API version, and its
declared required extensions and features, including `fragmentStoresAndAtomics`
required by framework device creation. Rejected candidates are logged.
An explicit `--gpu <index>` is validated but never silently replaced by a
different device. Optional capabilities retain their existing sample policy.
GPU indices must be unsigned decimal integers below `UINT32_MAX`; the reserved
automatic-selection marker `4294967295` is not a valid explicit index. Malformed
or overflowing values are rejected before selection; valid integers must also
identify an available device.

Custom framework callers of `Instance::get_suitable_gpu` must provide a
capability predicate; `VulkanSample` supplies it and configures the selected
device's requested features before logical-device creation.

The existing SDK unit runner exercises the shared selection policy without a
Vulkan device: compatible discrete preference, later compatible candidates,
integrated fallback, no compatible devices, explicit selection, and invalid
explicit indices:

```powershell
.\bin\sdk_unit_test.exe --test sample_framework.gpu_selection_respects_capabilities_and_explicit_index
```

### NSS-specific arguments (via `--app-arg`)

| NSS argument | Description | Default | Usage |
|---|---|---|---|
| `NSS_ENABLE` | Enable (`1`) or disable (`0`) NSS upscaling. | `1` | `--app-arg NSS_ENABLE=0` |
| `NSS_SCALE_FACTOR` | Upscale factor in `[1.0, 3.0]`. | `2.0` (realtime); `2.0` or first dataset ratio (dataset) | `--app-arg NSS_SCALE_FACTOR=2.0` |
| `NSS_QUALITY` | Quality mode: `0`=Quality, `1`=Balanced, `2`=Performance. | `1` | `--app-arg NSS_QUALITY=1` |
| `NSS_USE_COMPUTE` | Preprocess/postprocess path: `0`=fragment, `1`=compute. | `0` | `--app-arg NSS_USE_COMPUTE=1` |
| `NSS_LDR_MODE` | Experimental input mode: `0`=HDR, `1`=LDR. Realtime mode preprocesses rendered color to LDR; dataset mode treats the stored color as LDR without preprocessing it. | `0` | `--app-arg NSS_LDR_MODE=1` |
| `NSS_COLOR_FORMAT` | Initializes both NSS input and output/history color formats: `R11G11B10`, `RGBA16F`, or `RGBA32F`. | `R11G11B10` | `--app-arg NSS_COLOR_FORMAT=RGBA16F` |
| `NSS_INPUT_COLOR_FORMAT` | Optional input color format override. Accepted values are `R11G11B10`, `RGBA16F`, and `RGBA32F`; overrides `NSS_COLOR_FORMAT` for the input image only. | Value of `NSS_COLOR_FORMAT` | `--app-arg NSS_INPUT_COLOR_FORMAT=RGBA32F` |
| `NSS_OUTPUT_COLOR_FORMAT` | Optional output/history color format override. Accepted values are `R11G11B10`, `RGBA16F`, and `RGBA32F`; overrides `NSS_COLOR_FORMAT` for output and history images only. | Value of `NSS_COLOR_FORMAT` | `--app-arg NSS_OUTPUT_COLOR_FORMAT=R11G11B10` |
| `NSS_MANAGE_HISTORY` | History ownership: `0`=the sample supplies `outputTm1`, `1`=the SDK manages history. | `0` | `--app-arg NSS_MANAGE_HISTORY=1` |
| `NSS_DEBUG_CHECKING` | Enable runtime jitter diagnostics: `0`=disabled, `1`=enabled. | `0` | `--app-arg NSS_DEBUG_CHECKING=1` |
| `NSS_DEBUG_VIEW_MODE` | Debug view tile: `0`=4x4 overview, `1`-`16`=one fullscreen tile. Providing this argument enables debug view and requires `NSS_ENABLE_DEBUG_VIEW=ON`. | `0` | `--app-arg NSS_DEBUG_VIEW_MODE=6` |
| `NSS_DATASET_DIR` | Dataset root directory. Providing this argument enables dataset mode. | Not set | `--app-arg NSS_DATASET_DIR=path\to\dataset` |
| `NSS_DATASET_SEQUENCE` | Dataset sequence identifier. | `0000` | `--app-arg NSS_DATASET_SEQUENCE=0000` |
| `NSS_CONFIG_PATH` | Optional dataset `config.json` path override. Relative paths resolve from the current working directory or `NSS_DATASET_DIR`; absolute paths are used directly. Fails if explicitly set and missing. | `<NSS_DATASET_DIR>/config.json` | `--app-arg NSS_CONFIG_PATH=path\to\config.json` |
| `NSS_SAVE_EXR` | Save NSS outputs in dataset mode. This argument is ignored in realtime mode. | `0` | `--app-arg NSS_SAVE_EXR=1` |
| `NSS_OUTPUT_DIR` | Dataset output root. Relative paths are resolved from `NSS_DATASET_DIR`; absolute paths are used directly. The sample appends `nss_<ratio>/<sequence>`. | `result` | `--app-arg NSS_OUTPUT_DIR=results\baseline` |
| `NSS_FLAGS` | NSS create-context override flags (decimal or `0x`-prefixed hex). When omitted, the sample selects its required and configured flags. NSS uses HDR and FP16 by default; set `FFX_API_NSS_CONTEXT_FLAG_LOW_DYNAMIC_RANGE` for experimental LDR or `FFX_API_NSS_CONTEXT_FLAG_DISABLE_16BIT` for FP32. The preprocess/postprocess compute flags are `FFX_API_NSS_CONTEXT_FLAG_PRE_PROCESS_COMPUTE` and `FFX_API_NSS_CONTEXT_FLAG_POST_PROCESS_COMPUTE`; the SDK supports them independently, but this sample requires both flags to be set together because its resource state configuration is shared. | Not set | `--app-arg NSS_FLAGS=0x045` |

### NFRU-specific arguments (via `--app-arg`)

| NFRU argument | Description | Default | Usage |
|---|---|---|---|
| `NFRU_DATASET_DIR` | Dataset root directory. Providing this argument enables dataset mode. | Not set | `--app-arg NFRU_DATASET_DIR=path\to\dataset` |
| `NFRU_HDR` | HDR dataset replay with fragment stages. Bypasses loader tonemapping and submits scalar exposure to the SDK. Source metadata must declare `GTColorSpace=Linear` or `PQ_ST2084` (with `ReferenceWhiteNits`). Saved EXRs are unexposed linear values, including decoded PQ output. | `0` | `--app-arg NFRU_HDR=1` |
| `NFRU_HDR_FORMAT` | HDR image format: `RGBA16F`, `B10G10R10A2` (`VK_FORMAT_A2R10G10B10_UNORM_PACK32`) or `R10G10B10A2` (`VK_FORMAT_A2B10G10R10_UNORM_PACK32`). The withdrawn HDR-only `R11G11B10F` option is rejected. | `RGBA16F` | `--app-arg NFRU_HDR_FORMAT=B10G10R10A2` |
| `NFRU_HDR_ENCODING` | Image transfer encoding: `LINEAR` or `PQ`. Linear source EXRs are PQ-encoded on upload when requested; source PQ EXRs are first decoded using their metadata. No gamut conversion is applied. | `LINEAR` | `--app-arg NFRU_HDR_ENCODING=PQ` |
| `NFRU_REFERENCE_WHITE_NITS` | Finite positive PQ reference white in nits; must keep `10000 / referenceWhiteNits <= 65504`. | `203` | `--app-arg NFRU_REFERENCE_WHITE_NITS=203` |
| `NFRU_HDR_DISPLAY_TONEMAP` | HDR display presentation transform (`NFRU_HDR=1` only): `1`=decode PQ when needed, then apply per-frame exposure and Reinhard tonemapping for the SDR swapchain; `0`=passthrough raw stored values, including PQ code values. Display conversion does not modify saved EXRs and is automatically bypassed when `NFRU_DEBUG_VIEW=1`. | `1` | `--app-arg NFRU_HDR_DISPLAY_TONEMAP=0` |
| `NFRU_EXPOSURE` | Optional positive finite float exposure multiplier override for dataset replay. Overrides `config.json` and sequence JSON `Exposure` without editing dataset files. | Not set | `--app-arg NFRU_EXPOSURE=2.0` |
| `NFRU_EXPOSURE_ALT` | Optional positive finite float alternating exposure used on odd dataset replay steps (steps 1, 3, 5, ...) to test inter-frame exposure changes without resets. | Not set | `--app-arg NFRU_EXPOSURE_ALT=14.778` |
| `NFRU_DATASET_SEQUENCE` | Dataset sequence identifier. | `0000` | `--app-arg NFRU_DATASET_SEQUENCE=0000` |
| `NFRU_SCALE_FACTOR` | Dataset-mode scale factor in `[1.0, 3.0]`. | `2.0` or first dataset ratio | `--app-arg NFRU_SCALE_FACTOR=1.5` |
| `NFRU_CONFIG_PATH` | Optional dataset `config.json` path override. Relative paths resolve from the current working directory or `NFRU_DATASET_DIR`; absolute paths are used directly. Fails if explicitly set and missing. | `<NFRU_DATASET_DIR>/config.json` | `--app-arg NFRU_CONFIG_PATH=path\to\config.json` |
| `NFRU_SAVE_EXR` | Save generated frames. In realtime mode, generated frames are written to `result/nfru/interpolated/` and reference frames to `result/nfru/ground_truth/`. In dataset mode, interpolated frames are written to `<output_root>/nfru_<ratio>/<sequence>/`. Realtime saving is disabled on Android. | `0` | `--app-arg NFRU_SAVE_EXR=1` |
| `NFRU_OUTPUT_DIR` | Dataset output root in dataset mode. Relative paths are resolved from `NFRU_DATASET_DIR`; absolute paths are used directly. The sample appends `nfru_<ratio>/<sequence>`. | `result` | `--app-arg NFRU_OUTPUT_DIR=results\baseline` |
| `NFRU_ORBIT_SPEED` | Realtime camera rotation speed in degrees per frame, in `[0, 10]`. | `0.5` | `--app-arg NFRU_ORBIT_SPEED=2` |
| `NFRU_USE_FRAGMENT` | Selectable-stage path: `0`=compute, `1`=fragment. Fixed downsample stages remain fragment. | `1` | `--app-arg NFRU_USE_FRAGMENT=0` |
| `NFRU_ENABLE_MV_HINTS` | Enable optical-flow motion vector hints: `0`=disabled, `1`=enabled. | `0` | `--app-arg NFRU_ENABLE_MV_HINTS=1` |
| `NFRU_DEBUG_VIEW` | Enable the NFRU debug view at startup: `0`=disabled, `1`=enabled when built. If `FRAMEINTERPOLATION_ENABLE_DEBUG_VIEW=OFF`, the request is ignored with one warning per context and normal rendering continues. | `0` | `--app-arg NFRU_DEBUG_VIEW=1` |
| `NFRU_DEBUG_CHECKING` | Enable verbose per-frame NFRU runtime logs: `0`=disabled, `1`=enabled. | `0` | `--app-arg NFRU_DEBUG_CHECKING=1` |
| `NFRU_MANAGE_HISTORY` | History ownership: `0`=the sample supplies previous color and depth, `1`=the SDK manages history. | `1` | `--app-arg NFRU_MANAGE_HISTORY=0` |

Multiple arguments can be combined with commas:

```bash
--app-arg NSS_ENABLE=1,NSS_SCALE_FACTOR=2.0,NSS_FLAGS=0x045,NSS_QUALITY=1,NSS_DEBUG_VIEW_MODE=0
```

## Dataset Replay Config

Per-frame `Frame` and `FrameNumber` are equivalent explicit indices; when both
are present they must agree. Metadata array order does not change frame
association. The loaders reject duplicate/out-of-range indices and non-finite
effective motion/jitter scales, including overflow after multiplying finite
metadata values by config multipliers or converting jitter to render pixels.

Dataset replay optionally reads `config.json` from the dataset root (or from the path specified by `NSS_CONFIG_PATH` / `NFRU_CONFIG_PATH`). When using the default `<dataset>/config.json` location, the file and every field are optional; when `NSS_CONFIG_PATH` or `NFRU_CONFIG_PATH` is explicitly set, the file must exist.

With `NSS_SAVE_EXR=0` or `NFRU_SAVE_EXR=0`, replay setup does not create result
directories. Enabling export creates directories and can overwrite matching
EXRs. Both NSS and NFRU support external output roots (`NSS_OUTPUT_DIR` and
`NFRU_OUTPUT_DIR`) and external config files (`NSS_CONFIG_PATH` and
`NFRU_CONFIG_PATH`), so parameter sweeps can run against a read-only source
dataset without copying or modifying dataset files. Both samples flush any
pending readback slots on clean exit after `vkDeviceWaitIdle` so bounded runs
with `--stop-after-frame` write every dispatched frame to disk.

The [replay runner](../tools/dataset_replay/README.md) always uses `--offscreen`
(no display, surface or swapchain) and defaults to all source frames and four
jitter sign variants. Explicit sweeps combine only requested
axes, with sign-only scale defaults; explicit frame limits remain available
for smoke tests. `ReverseZ` (depth convention state) and `FlipDepth` (depth
pixel transform action) can be overridden independently: when `ReverseZ` is
explicitly specified in `config.json`, it directly sets the SDK depth-inverted
context flag (`depthInverted`) regardless of `FlipDepth`, while `FlipDepth=true`
uploads `1.0 - depth`. When `ReverseZ` is omitted from `config.json`, legacy
configs setting `FlipDepth=true` retain `depthInverted = sequence.ReverseZ XOR
FlipDepth` for backward compatibility. Both NSS and NFRU loaders also honor the
optional sequence-level `DepthInfinite` boolean in `<sequence>.json`: `true`
enables the SDK infinite-depth flag (`FFX_API_NSS_CONTEXT_FLAG_DEPTH_INFINITE`
/ `FFX_API_FG_CONTEXT_FLAG_ENABLE_DEPTH_INFINITE`) regardless of
`CameraFarPlane`/`FarPlane` values, `false` requires a positive finite
`CameraFarPlane`/`FarPlane`, and omission retains the legacy convention
(`-1`—or any negative legacy value accepted by the loader—enables infinite
depth, while `0` is rejected).

### NSS Config

For NSS, the supported fields are:

```json
{
    "Exposure": 7.389056,
    "ReverseZ": true,
    "FlipDepth": false,
    "MotionVectorsJitterCancellation": false,
    "JitterScale": [1.0, 1.0],
    "MotionVectorScale": [1.0, 1.0]
}
```

- `Exposure`: Exposure multiplier override. The value must be finite and greater than zero. The sample passes `Exposure` to NSS for every frame. Without the override, it uses each frame's `Exposure` value from the sequence JSON.
- `ReverseZ`: Optional boolean override of the effective SDK depth-inverted state (`FFX_API_NSS_CONTEXT_FLAG_DEPTH_INVERTED`). When explicitly set, `depthInverted` is decoupled from `FlipDepth`. When omitted, falls back to `sequence.ReverseZ XOR FlipDepth`.
- `FlipDepth`: Optional boolean depth-pixel transform action. When `true`, uploads `1.0 - depth`. Does not modify `depthInverted` when `ReverseZ` is explicitly set in `config.json` (when `ReverseZ` is omitted, preserves legacy `sequence.ReverseZ XOR FlipDepth`). The default is `false`.
- `MotionVectorsJitterCancellation`: Optional boolean override of the same top-level sequence field (legacy default `false`). Both config `true` and `false` override the sequence value. The effective setting is logged and selects `FFX_API_NSS_CONTEXT_FLAG_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION`. Explicit `NSS_FLAGS` still owns the complete context flag mask.
- `JitterScale`: Optional two-element array of finite numbers `[jx_mult, jy_mult]`. Multiplies each frame's loaded `X` and `Y` jitter offsets by `jx_mult` and `jy_mult` respectively (default `[1.0, 1.0]`). Use `±1.0` to test jitter axis sign polarity or other values to scale jitter amplitude.
- `MotionVectorScale`: Optional two-element array of finite numbers `[mvx_mult, mvy_mult]`. Multiplies each frame's loaded or default `MotionVectorScale` components by `mvx_mult` and `mvy_mult` respectively (default `[1.0, 1.0]`).

NSS reads `<sequence>.json` and images under `<ratio>/color/<sequence>`, `<ratio>/depth/<sequence>`, and `<ratio>/motion/<sequence>`. It also accepts the legacy `colour` directory name. Decimal ratios use underscores, so scale factor `1.5` maps to directory `x1_5` and JSON key `x1_5_index` under `UpscalingRatiosIndices`. When `NSS_SCALE_FACTOR` is omitted, dataset replay selects `x2` if available, or the dataset's first declared ratio otherwise. With `NSS_SAVE_EXR=1`, output is written to `<dataset>/result/nss_<ratio>/<sequence>/####.exr` by default. Set `NSS_OUTPUT_DIR` to change the output root; relative values are resolved from the dataset directory and absolute values are used directly, after which the sample appends `nss_<ratio>/<sequence>/####.exr`.

NSS also reads the optional per-frame `MotionVectorScale` array from the sequence JSON. It must contain exactly two finite numbers, `[x, y]`, which are multiplied by `config.json`'s `MotionVectorScale` (default `[1.0, 1.0]`) and passed to the dispatch. When absent in the sequence JSON, the sample starts from the legacy default `[-renderWidth, -renderHeight]` for that frame. Malformed values cause dataset loading to fail.

NSS dataset replay requires successful context creation by default; if creation
fails, replay stops rather than proceeding without upscaled output. Set
`NSS_ENABLE=0` for input-only playback without upscaled EXRs.

### NFRU Config

For NFRU, the supported fields are:

```json
{
    "Tonemap": true,
    "Exposure": 7.389056,
    "ReverseZ": true,
    "FlipDepth": false,
    "MotionVectorsJitterCancellation": false,
    "JitterScale": [1.0, 1.0],
    "MotionVectorScale": [1.0, 1.0],
    "TransposeViewProjectionOnLoad": true
}
```

- `Tonemap`: In SDR mode (`NFRU_HDR=0`), if `true` (default), the sample applies Reinhard tonemapping (`c * Exposure / (1 + c * Exposure)`) to the color EXR before converting it to `R8G8B8A8_UNORM`; if `false`, the loader skips tonemapping and `Exposure` is unused by the loader. In HDR mode (`NFRU_HDR=1`), loader tonemapping is always bypassed so linear FP16 values are uploaded directly, while `Exposure` is still active and submitted to NFRU via `ffx::DispatchDescFrameGenerationPrepareHdr`.
- `Exposure`: Positive finite linear exposure multiplier override (NSS convention). In SDR mode (`NFRU_HDR=0`), used by loader tonemapping when `Tonemap=true`. In HDR mode (`NFRU_HDR=1`), submitted to NFRU per frame and also applied by the separate swapchain display pass when `NFRU_HDR_DISPLAY_TONEMAP=1`. Can also be overridden from the command line with `NFRU_EXPOSURE` (and alternated across steps with `NFRU_EXPOSURE_ALT`).
- `ReverseZ`: Optional boolean override of the effective SDK depth-inverted state (`FFX_API_FG_CONTEXT_FLAG_ENABLE_DEPTH_INVERTED`). When explicitly set, `depthInverted` is decoupled from `FlipDepth`. When omitted, falls back to `sequence.ReverseZ XOR FlipDepth`.
- `FlipDepth`: Optional boolean depth-pixel transform action. When `true`, uploads `1.0 - depth`. Does not modify `depthInverted` when `ReverseZ` is explicitly set in `config.json` (when `ReverseZ` is omitted, preserves legacy `sequence.ReverseZ XOR FlipDepth`). The default is `false`.
- `MotionVectorsJitterCancellation`: Optional boolean override of the same top-level sequence field (legacy default `false`). Both config `true` and `false` override the sequence value. The effective setting is logged and selects `FFX_API_FG_CONTEXT_FLAG_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION`.
- `JitterScale`: Optional two-element array of finite numbers `[jx_mult, jy_mult]`. Multiplies each frame's loaded `X` and `Y` jitter offsets by `jx_mult` and `jy_mult` respectively (default `[1.0, 1.0]`).
- `MotionVectorScale`: Optional two-element array of finite numbers `[mvx_mult, mvy_mult]`. Multiplies each frame's loaded or default `MotionVectorScale` components by `mvx_mult` and `mvy_mult` respectively (default `[1.0, 1.0]`).
- `TransposeViewProjectionOnLoad`: Transpose each JSON `ViewProjection` matrix while loading. The default is `true`.

When a NFRU frame omits `MotionVectorScale`, its base scale is
`[-renderWidth, -renderHeight]`, matching the NSS legacy default.
The config value remains a component-wise multiplier, not an absolute scale.
Use unjittered matrices; the [dataset validator](../tools/dataset_validator/README.md)
can diagnose layout, depth/matrix Z mismatches, per-axis jitter and cancellation
before the [replay tool](../tools/dataset_replay/README.md) applies overrides.

NFRU dataset replay reads `<sequence>.json`, full-resolution color from `ground_truth/<sequence>`, depth from `<ratio>/depth/<sequence>`, and two-frame motion vectors from `<ratio>/motion_m2/<sequence>`. If `motion_m2` is absent, the sample uses `<ratio>/motion_t-2/<sequence>`. When `NFRU_SCALE_FACTOR` is omitted, replay selects `x2` if available, or the dataset's first declared ratio (for example `x1`) otherwise. Replay consumes even-numbered source frames. Any source frame marked `Reset` initializes history and is not saved; subsequent interpolated outputs use their source timeline index, for example `0001.exr`, `0003.exr`, and `0005.exr`. Set `NFRU_OUTPUT_DIR` to write outputs under `<output_root>/nfru_<ratio>/<sequence>/####.exr` instead of `<dataset>/result/nfru_<ratio>/<sequence>/####.exr`.

## Command Line Options Example Commands

**Windows - run at 1920x1080 (2x NSS upscaling from 960x540):**

```powershell
.\build\samples\app\bin\debug\AMD64\vulkan_samples.exe sample nss --width 1920 --height 1080
```

> **Note:** Exact 2x NSS uses the static LUT path. Non-2x ratios are supported through the dynamic LUT pass; for better performance, prefer input/output sizes that reduce to smaller modulo values.

**Windows - disable NSS:**

```powershell
.\build\samples\app\bin\debug\AMD64\vulkan_samples.exe sample nss --app-arg NSS_ENABLE=0
```

**Windows - headless automation, exit after frame 300:**

```powershell
.\build\samples\app\bin\debug\AMD64\vulkan_samples.exe sample nss --headless-surface --hideui --stop-after-frame 300 --force-close
```

**Windows - NSS dataset replay:**

```powershell
.\build\samples\app\bin\debug\AMD64\vulkan_samples.exe sample nss --always-render --stop-after-frame 300 --force-close --app-arg "NSS_DATASET_DIR=path\to\dataset,NSS_DATASET_SEQUENCE=0000,NSS_SCALE_FACTOR=2.0,NSS_SAVE_EXR=1"
```

To keep replay output outside the dataset, provide an absolute output root:

```powershell
.\build\samples\app\bin\debug\AMD64\vulkan_samples.exe sample nss --always-render --stop-after-frame 300 --force-close --app-arg "NSS_DATASET_DIR=path\to\dataset,NSS_DATASET_SEQUENCE=0000,NSS_SCALE_FACTOR=2.0,NSS_SAVE_EXR=1,NSS_OUTPUT_DIR=D:\replay-results"
```

**Windows - NFRU:**

```powershell
# Rotate 1 degree per frame:
.\build\samples\app\bin\debug\AMD64\vulkan_samples.exe sample nfru --app-arg NFRU_ORBIT_SPEED=1

# Save generated and reference frames in realtime mode:
.\build\samples\app\bin\debug\AMD64\vulkan_samples.exe sample nfru --app-arg NFRU_SAVE_EXR=1

# Dataset replay (SDR):
.\build\samples\app\bin\debug\AMD64\vulkan_samples.exe sample nfru --always-render --app-arg "NFRU_DATASET_DIR=path\to\dataset,NFRU_DATASET_SEQUENCE=0000"

# Dataset replay (Linear FP16 HDR, saves unexposed linear FP16 EXRs while presenting tonemapped SDR preview):
.\build\samples\app\bin\debug\AMD64\vulkan_samples.exe sample nfru --always-render --app-arg "NFRU_DATASET_DIR=path\to\dataset,NFRU_DATASET_SEQUENCE=0000,NFRU_HDR=1,NFRU_SAVE_EXR=1"

# Dataset replay (Linear FP16 HDR with custom / alternating inter-frame exposure):
.\build\samples\app\bin\debug\AMD64\vulkan_samples.exe sample nfru --always-render --app-arg "NFRU_DATASET_DIR=path\to\dataset,NFRU_DATASET_SEQUENCE=0000,NFRU_HDR=1,NFRU_EXPOSURE=2.0,NFRU_EXPOSURE_ALT=14.778,NFRU_SAVE_EXR=1"

# Packed 10-bit PQ (change B10G10R10A2 to R10G10B10A2 to exercise the other channel order):
.\build\samples\app\bin\release\AMD64\vulkan_samples.exe sample nfru --offscreen --always-render --stop-after-frame 8 --app-arg "NFRU_DATASET_DIR=path\to\dataset,NFRU_DATASET_SEQUENCE=0000,NFRU_HDR=1,NFRU_HDR_FORMAT=B10G10R10A2,NFRU_HDR_ENCODING=PQ,NFRU_REFERENCE_WHITE_NITS=203,NFRU_EXPOSURE=0.25,NFRU_EXPOSURE_ALT=4,NFRU_SAVE_EXR=1"
```

The PQ display pass decodes to linear before exposure and Reinhard SDR preview
mapping, without changing the NFRU output image. `NFRU_HDR_DISPLAY_TONEMAP=0`
shows raw encoded output instead. Saved EXRs are decoded linear values relative
to reference white, not PQ code values. This preview is not an HDR10 swapchain
or a Rec.2020-to-SDR gamut conversion.
Debug-view EXRs retain raw visualization values; reset-copy frames retain
decoded linear color.

**Android - hide UI:**

```bash
adb shell am start-activity \
    -n com.khronos.vulkan_samples/com.khronos.vulkan_samples.SampleLauncherActivity \
    --es cmd "sample\ nss\ --hideui"
```

**Android - custom NSS settings:**

```bash
adb shell am start-activity \
    -n com.khronos.vulkan_samples/com.khronos.vulkan_samples.SampleLauncherActivity \
    --es cmd "sample\ nss\ --app-arg\ NSS_ENABLE=1,NSS_SCALE_FACTOR=2.0,NSS_QUALITY=1"
```

**Android - NSS dataset replay:**

```bash
adb push /path/to/dataset /sdcard/Android/data/com.khronos.vulkan_samples/files/
adb shell "chmod -R 777 /sdcard/Android/data/com.khronos.vulkan_samples/files/dataset"
adb shell am start-activity -n com.khronos.vulkan_samples/com.khronos.vulkan_samples.SampleLauncherActivity --es cmd "sample\ nss\ --app-arg\ NSS_DATASET_DIR=/sdcard/Android/data/com.khronos.vulkan_samples/files/dataset,NSS_DATASET_SEQUENCE=0000,NSS_SAVE_EXR=1"

# Wait until the replay finishes
adb pull /sdcard/Android/data/com.khronos.vulkan_samples/files/dataset/result/nss_x2 /path/to/dataset/result
```

---

## NSS Sample Details

### Overview

The NSS sample renders the Sponza scene at a lower render resolution (determined by `NSS_SCALE_FACTOR`) and upscales it to the window/surface resolution using NSS. A first-person camera lets you fly through the scene to evaluate temporal upscaling quality.

The sample supports two input modes:

- **Realtime mode (default).** The sample renders the low-resolution Sponza scene and generates the NSS output each frame.
- **Dataset mode (when `NSS_DATASET_DIR` is provided).** The sample loads color, depth, motion-vector, and frame metadata from EXR and JSON files instead of rendering Sponza.

The program flow is:

1. The scene pipeline produces low-resolution **color**, **velocity** (motion vector), and **depth** images.
2. These images are passed to the **NSS dispatch** to upscale into a high-resolution output.
3. The result is passed to the post-processing pipeline to render the final image to the screen.

### UI controls - display modes

| Display mode | Description |
|-------------|-------------|
| **Final Output** | Final upscaled image produced by NSS |
| **NSS Debug** | NSS internal visualization tiles. See the [Debug view tile reference](../docs/NSS/NSS.md#debug-view-tile-reference) section.|

When **NSS Debug** is selected, a **Debug View Mode** combo box is shown:

- `0` - 4x4 tiled overview of all 16 debug tiles.
- `1`-`16` - single debug tile fullscreen.

### NSS sample UI panel

| Element | Description |
|---|---|
| Mode | Current input mode: `Realtime` or `Dataset`. |
| NSS | Whether the NSS context is enabled. |
| Path | Active execution path: `Fragment` or `Compute`. |
| Display mode | Selects `Final Output` or `NSS Debug`. |
| Debug View Mode | `Overview (4x4)` or one of the 16 debug tiles. |
| Jitter Scale | Realtime mode only. Sub-pixel jitter multiplier. |
| Current Jitter | Realtime mode only. Current frame jitter offset in pixels. |
| Frame | Dataset mode only. Current frame and total frame count. |
| Sequence | Dataset mode only. Sequence identifier. |
| Save EXR | Whether dataset output saving is enabled. |
| Output Dir | Directory where saved NSS EXR files are written. |
| History | History ownership: `Application` or `SDK` managed. |
| Scale | NSS upscale factor. |
| Quality | Active quality preset: `0` = Quality, `1` = Balanced, `2` = Performance. |
| Flags | NSS create-context flags. |
| Render | Render resolution. |
| Display | Display resolution. |
| LOD | Realtime mipmap LOD bias; dataset mode displays `N/A`. |

---


## NFRU Sample Details

The NFRU sample demonstrates how to use Neural Frame Rate Upscaling for frame generation.

### Overview

The sample supports two modes, selected automatically at startup:

**Realtime mode** (default, when `NFRU_DATASET_DIR` is not set):

1. The Sponza scene is rendered each frame, producing three attachments: **color** (R8G8B8A8_UNORM), **motion vectors** (R16G16_SFLOAT), and **depth** (D32_SFLOAT).
2. The camera rotates by `NFRU_ORBIT_SPEED` degrees per frame.
3. When `NFRU_SAVE_EXR=1`:
    - The scene is rendered with stride-2 motion vectors and frames alternate between generated and original, so each generated/original pair stays aligned.
    - Even frames call NFRU dispatch and save the generated image to `result/nfru/interpolated/` (relative to the project root). Each even frame N produces the interpolated frame N-1.
    - Odd frames skip NFRU dispatch, display the original rendered color, and save it to `result/nfru/ground_truth/` as the reference for that same odd frame.
4. When `NFRU_SAVE_EXR=0`, NFRU is dispatched every frame and the output is displayed directly.

**Dataset mode** (when `NFRU_DATASET_DIR` is provided):

1. Load dataset parameters from `<NFRU_DATASET_DIR>/<NFRU_DATASET_SEQUENCE>.json`.
2. For each step, load three EXR files from disk:
   - **Color** - in SDR mode (`NFRU_HDR=0`), tonemapped and converted to `R8G8B8A8_UNORM`. HDR dataset replay (`NFRU_HDR=1`, `NFRU_USE_FRAGMENT=1`) accepts `GTColorSpace=Linear`, or `GTColorSpace=PQ_ST2084` with `ReferenceWhiteNits`. It converts into the requested `NFRU_HDR_FORMAT` and `NFRU_HDR_ENCODING` without loader tonemapping. The default is unexposed linear `R16G16B16A16_SFLOAT`; packed `B10G10R10A2` and `R10G10B10A2` also support PQ with `NFRU_REFERENCE_WHITE_NITS`. Values beyond the target range are clipped with a warning; packed LINEAR is limited to `[0,1]`, while PQ is limited to 10,000 nits.
   - **Depth** - loaded as R32F.
   - **Motion vectors** - converted to R16G16_SFLOAT.
3. Copy the data to GPU images, then call NFRU dispatch using the dataset camera parameters (and in HDR mode, submit the per-frame scalar `Exposure` via `ffx::DispatchDescFrameGenerationPrepareHdr`).
4. When `NFRU_SAVE_EXR=1`, interpolated frames are read back directly from NFRU's output image (before the display pass) and written to `<NFRU_DATASET_DIR>/result/nfru_<ratio>/<NFRU_DATASET_SEQUENCE>/`. HDR readback is decoded to unexposed linear EXR, including when the actual output image stores PQ.
5. For on-screen presentation in HDR mode, a separate display pass (`display_hdr.frag`) decodes PQ when needed, then applies the frame's exposure and Reinhard tonemapping (`NFRU_HDR_DISPLAY_TONEMAP=1`, bypassed in debug view). This previews HDR on an SDR swapchain without altering the NFRU output image or saved EXR artifacts. Disabling display tonemapping shows the raw stored output.


### NFRU sample UI panel

| Element | Description |
|---|---|
| Mode | Displays `Realtime` or `Dataset`. |
| Path | Displays the selected execution path: `Fragment` or `Compute`. |
| Color path | HDR mode only (`NFRU_HDR=1`). Displays the selected encoding and format, such as `HDR (LINEAR RGBA16F)`, `HDR (PQ_ST2084 B10G10R10A2)` or `HDR (PQ_ST2084 R10G10B10A2)`. |
| Exposure | HDR mode only (`NFRU_HDR=1`). Active per-frame linear exposure multiplier submitted to NFRU and the display pass. |
| Frame | Realtime: current frame number. Dataset: `current / total` frames. |
| Completed | Dataset mode only. Shown when all replay frames have been dispatched. |
| Frame Generated by NFRU | Shown in green when the displayed frame was produced by NFRU; yellow (`Original`) otherwise. |
| Output | Shown when EXR saving is enabled. Displays the interpolated-output directory. Realtime saving is disabled on Android. |
| GT | Shown when EXR saving is enabled in Realtime mode. Displays the ground-truth directory. Realtime saving is disabled on Android. |
| NFRU Debug View | Enables the NFRU debug visualization. |
| HDR Display Tonemap | HDR mode only (`NFRU_HDR=1`). Toggles exposure + Reinhard tonemapping on the swapchain display pass (does not affect NFRU output or saved EXRs). |
| Orbit speed (deg/frame) | Realtime mode only. Slider (`0`-`10`) controlling `NFRU_ORBIT_SPEED`. |

---

## RenderDoc Capture

Because NSS and NFRU use Arm Vulkan ML extensions (`VK_ARM_tensors`,
`VK_ARM_data_graph`, and `VK_ARM_data_graph_optical_flow`), use the recommended
version of
[RenderDoc for Arm GPUs](../docs/compatibility_matrix.md#external-tools) when
capturing and replaying sample frames.

> **Warning:** Do **not** use upstream `renderdoc.org` builds. Upstream RenderDoc
> lacks support for `VK_ARM_tensors`, `VK_ARM_data_graph`, and
> `VK_ARM_data_graph_optical_flow`, which disables NSS and NFRU when attached.

### Windows and Linux

On desktop platforms, the optional `-DVKB_RENDERDOC=ON` CMake flag enables the
`--renderdoc-frame <n>` command-line option so you can capture a specific frame
without keyboard input (including in `--offscreen` or `--headless-surface`
runs).

> On desktop GPUs without Arm Neural Accelerator hardware, keep the
> [Vulkan Emulation Layer](#vulkan-emulation-layer-setup) environment variables
> active during both capture and replay.
>
> On Windows, if upstream RenderDoc (`renderdoc.org`) is also installed, set
> `VK_IMPLICIT_LAYER_PATH` to point to your RenderDoc for Arm GPUs installation
> directory (or disable/uninstall the upstream implicit layer) so the Vulkan
> loader picks RenderDoc for Arm GPUs instead of the upstream layer.
>
> For **NFRU captures**, ensure the swapchain/backbuffer uses an 8-bit format
> (for example, `r.DefaultBackBufferPixelFormat=0` in Unreal Engine) and
> capture **2 consecutive frames**, because NFRU performs a dual-present per
> rendered frame (the original frame and the interpolated frame).

**Step 1 - Build the samples with RenderDoc support:**

Set `RENDERDOC_ROOT` to your RenderDoc installation directory (or pass
`-DRENDERDOC_INCLUDE_DIR=<path>` in `--cmake-args`) and add
`-DVKB_RENDERDOC=ON`:

**Windows:**

```powershell
$env:RENDERDOC_ROOT = "C:\Program Files\Arm\Arm Performance Studio\renderdoc_for_arm_gpus"
python build.py -t Debug -b vk_windows_x64 --build-samples --cmake-args="-DVKB_RENDERDOC=ON"
```

**Linux:**

```bash
export RENDERDOC_ROOT="/path/to/renderdoc_for_arm_gpus"
python build.py -t Release -b vk_linux_x64 --build-samples --cmake-args="-DVKB_RENDERDOC=ON"
```

**Step 2 - Capture a frame:**

Run from the repository root under `renderdoccmd capture` and pass
`--renderdoc-frame <n>` (set `--stop-after-frame` to at least `<n>` so the
sample does not exit before the target frame is rendered):

**Windows:**

```powershell
& "$env:RENDERDOC_ROOT\renderdoccmd.exe" capture `
    --wait-for-exit --working-dir . --capture-file nss `
    .\build\samples\app\bin\debug\AMD64\vulkan_samples.exe `
    sample nss --offscreen --hideui --renderdoc-frame 10 --stop-after-frame 10 --force-close
```

**Linux:**

```bash
"$RENDERDOC_ROOT/bin/renderdoccmd" capture \
    --wait-for-exit --working-dir . --capture-file nss \
    ./build_linux_x64/Release/samples/app/bin/Release/x86_64/vulkan_samples \
    sample nss --offscreen --hideui --renderdoc-frame 10 --stop-after-frame 10
```

`--capture-file` specifies the output path prefix: the commands above save the
captured frame to `nss_capture.rdc` relative to the repository root.
You can also launch `vulkan_samples` from the **Launch Application** tab in the
RenderDoc GUI (with **Working Directory** set to the repository root), either by
passing `--renderdoc-frame 10` in **Command-line Arguments** or by pressing
**F12** during a windowed run.

### Android

RenderDoc requires a `debuggable` APK on Android (`-t Debug` enables this
automatically, whereas `-t Release` does not).

**Step 1 - Build and install the Debug APK:**

**Windows:**

```powershell
$env:JAVA_HOME = "path\to\jdk21"
$env:NDK_ROOT  = "path\to\ndk"

python build.py -t Debug -b vk_android_arm --build-samples
adb install -r samples/build/android_gradle/app/build/outputs/apk/debug/vulkan_samples-debug.apk
```

**Linux:**

```bash
python build.py --docker -t Debug -b vk_android_arm --android-api 33 --build-samples
adb install -r samples/build/android_gradle/app/build/outputs/apk/debug/vulkan_samples-debug.apk
```

If sample assets and shaders have not been staged on the device yet, push them
as shown in [Run the Samples - Android](#android-1) (Step 2).

**Step 2 - Connect to the device in RenderDoc:**

Connect the Android device over USB (`adb devices`), keep the screen unlocked,
and open **RenderDoc for Arm GPUs**. In the **Replay Context** selector at the
bottom-left corner of the window, switch from **Local** to your Android device.
On first connection, if the phone opens the **All files access** permission
screen for RenderDoc, enable it so the remote server can write capture settings.

**Step 3 - Launch the sample and capture a frame:**

Open the **Launch Application** tab, configure the following fields, and click
**Launch**:

- **Executable Path:** `com.khronos.vulkan_samples/com.khronos.vulkan_samples.SampleLauncherActivity`
- **Intent Arguments:** `-e sample nss` (or use `--es cmd "..."` to pass
  additional flags; see
  [Command Line Options Example Commands](#command-line-options-example-commands))

Once the scene is rendering on the phone, click **Capture Frame(s) Immediately**.
Captured frames appear in the **Captures collected** panel: double-click a
capture to open and replay it on the phone's GPU, or right-click and choose
**Save** to save the `.rdc` file locally.
