# Arm&reg; Neural Graphics SDK for Game Engines Developer Guide

This document is Non-Confidential.
Copyright &copy; 2025–2026 Arm Limited.

This document is licensed under the Creative Commons Attribution-NoDerivatives 4.0 International License. A copy of the license is available at: https://creativecommons.org/licenses/by-nd/4.0/.

The license permits copying and redistribution of the document, but does not permit adapted versions to be shared, in each case, subject to the terms of the license.

Except for the rights expressly granted under that license, Arm reserves all rights in this document.

The use or implementation of the information contained in this document may be protected by one or more patents or pending patent applications.

The Arm corporate logo and words marked with &reg; or &trade; are registered trademarks or trademarks of Arm Limited or its affiliates in the United States and/or elsewhere. Other brands and names mentioned in this document may be trademarks of their respective owners.
The Creative Commons license does not grant any patent or trademark rights, including permission to use Arm’s trademarks or logos separately from this document or in any manner that suggests that Arm sponsors, endorses or is associated with any person, product or service. This does not prevent Arm’s trademarks or logos from being reproduced as they appear within a copy or extract of the document permitted under the license. References in this document to third-party products or services do not constitute Arm’s approval or endorsement of them.

For guidance on the use of Arm’s trademarks and logos, see Arm’s trademark usage guidelines at https://www.arm.com/company/policies/trademarks.

The content of this document is provided for informational purposes only and is based on information available as at its date of issue. The information, products and solutions described in this document may change without notice, and this document may contain technical inaccuracies or typographical errors.

Users are responsible for compliance with all applicable export control and sanctions laws and regulations.

See also: [Useful resources](#useful-resources)

# Table of contents

- [Arm® Neural Graphics SDK for Game Engines Developer Guide](#arm-neural-graphics-sdk-for-game-engines-developer-guide)
- [Table of contents](#table-of-contents)
- [Introduction](#introduction)
- [Before you begin](#before-you-begin)
- [Project layout](#project-layout)
- [Build the SDK](#build-the-sdk)
  - [Environment preflight](#environment-preflight)
  - [Native builds](#native-builds)
    - [Build directories and migration](#build-directories-and-migration)
  - [Optional shader stages](#optional-shader-stages)
  - [Docker builds](#docker-builds)
- [Integrate the SDK](#integrate-the-sdk)
  - [Add the SDK to your project](#add-the-sdk-to-your-project)
  - [Include headers](#include-headers)
  - [Core API](#core-api)
  - [Enable Vulkan extensions](#enable-vulkan-extensions)
  - [Resources and resource states](#resources-and-resource-states)
  - [Create, dispatch, reset, and destroy a context](#create-dispatch-reset-and-destroy-a-context)
    - [Synchronization and context lifecycle](#synchronization-and-context-lifecycle)
  - [Choosing SDK configuration](#choosing-sdk-configuration)
  - [Diagnostics and memory](#diagnostics-and-memory)
- [ML Emulation Layer for Vulkan](#ml-emulation-layer-for-vulkan)
    - [Download the emulation layer](#download-the-emulation-layer)
  - [Vulkan Configurator](#vulkan-configurator)
  - [Environment variables](#environment-variables)
- [Verify your integration](#verify-your-integration)
- [Terminology](#terminology)
- [Detailed technical documentation](#detailed-technical-documentation)
- [Useful resources](#useful-resources)

# Introduction

The Arm&reg; Neural Graphics Software Development Kit (SDK) is a Vulkan-based, engine-agnostic framework for neural rendering in game engines. It derives from AMD FidelityFX SDK 1.1.3 and supports:

- **Neural Super Sampling (NSS)** for temporal super resolution.
- **Neural Frame Rate Upscaling (NFRU)** for frame interpolation.

Follow this guide in order to build and complete a first SDK integration, including API behavior, resource states, synchronization, context lifecycle, diagnostics, and memory queries shared by NSS and NFRU. The [NSS](NSS/NSS.md) and [NFRU](NFRU/NFRU.md) guides provide component-specific descriptors and resource contracts. The [integration troubleshooting guide](integration_troubleshooting.md) provides a symptom-oriented validation flow with visual examples.

![Neural Graphics SDK](images/arm_ng_sdk.svg "Neural Graphics Game Engine SDK.")

# Before you begin

Install the following before building. For supported and recommended tool
versions, see [Build Tool Versions](compatibility_matrix.md#build-tool-versions).

| Tool | Purpose |
|-------------|--------------------|
| Git | Clone the repository and initialize submodules. |
| Git LFS | Install [Git Large File Storage](https://git-lfs.com/) to download the binary dependencies stored in Git LFS. |
| Python | Run `build.py`. |
| CMake | Configure and build the SDK. |
| Ninja | Build the SDK on Linux and Android. |
| Vulkan SDK | Provide Vulkan headers and shader build tools. |
| Android NDK | Build for native Android AArch64; set `ANDROID_NDK` or `NDK_ROOT`. |

The build script provides Windows x64, Linux x64, Linux AArch64, and Android AArch64 targets. Build-target availability is not a guarantee of device or driver compatibility; check the [compatibility matrix](compatibility_matrix.md). Integration requires familiarity with Vulkan device creation, command buffers, resource states, and synchronization.

After installing Git LFS, initialize it, clone the repository, and fetch all
submodules and LFS binary payloads:

```bash
git lfs install
git clone https://github.com/arm/neural-graphics-sdk-for-game-engines.git
cd neural-graphics-sdk-for-game-engines
git submodule update --init --recursive
git lfs pull
git submodule foreach --recursive git lfs pull
```

# Project layout

| Path | Purpose |
|------|---------|
| `ffx-api/include/ffx_api/` | Public API headers for C++ integration, with C-linkage entry points. The opt-in `ffx_api_resource_convert.h` bridge also supports C11 with both `ffx-api/include` and `sdk/include` on the include path; this does not make the other integration headers C-compatible. |
| `sdk/include/FidelityFX/` | SDK host and GPU headers. |
| `sdk/src/backends/vk/` | Vulkan backend implementation and data graphs. |
| `sdk/src/components/` | NSS, frame interpolation, and optical-flow implementations. |
| `samples/` | NSS and NFRU sample applications. |
| `docs/` | User and component documentation. |
| `bin/` | Build output, including libraries and optional Vulkan layer artifacts. |

# Build the SDK

Inspect all supported targets and options before selecting a build:

```bash
python build.py -h
```

Successful builds place SDK libraries in `bin/` by default (`FFX_OUTPUT_ROOT`, defaulting to `${CMAKE_HOME_DIRECTORY}/bin`). Pass `-DFFX_OUTPUT_ROOT=<path>` (for example via `--cmake-args="-DFFX_OUTPUT_ROOT=<path>"`) to redirect `ngsdk_<platform>`, `ffx_sdk/<platform>/*` archives, and `VkLayer_arm_NG` plus its manifest staging to a custom directory; `unit_test` and build tools remain under `bin/`. In `build.py --docker`, a custom `FFX_OUTPUT_ROOT` outside the repository checkout is bind-mounted into the container so artifacts persist on the host. Standalone `layer/` and `samples/` builds also honor `-DFFX_OUTPUT_ROOT=<path>`. Because `NGLayer` and Android `ngsdk_<platform>` (`DEBUG_POSTFIX ""`, `RELWITHDEBINFO_POSTFIX ""`) do not use per-configuration filename suffixes, building distinct configurations side by side requires separate `FFX_OUTPUT_ROOT` paths. Vulkan layer libraries and manifests are staged there when `FFX_BUILD_NGLAYER=ON` (the default for shared SDK builds; static SDK builds omit the layer because `VK_LAYER_ARM_NG` requires the shared SDK runtime); pass `--cmake-args="-DFFX_BUILD_NGLAYER=OFF"` to omit the layer target and staging without removing older output files. `build.py` selects shared SDK libraries by default; `--build-samples` selects static libraries and cannot be combined with `-DFFX_BUILD_AS_DLL=ON`. Direct CMake builds default to static libraries. Reuse of a build directory retains cached options; use `--clean` to reset them and verify the effective CMake settings.

SDK targets use the bundled ARM-enabled Vulkan headers from the first CMake
configuration. The Vulkan loader library is still located through the installed
Vulkan SDK or system libraries. Repeating an unchanged build after a clean
build does not require an extra rebuild to switch header paths.

On Windows, `build.py` uses a single Visual Studio build tree at `build`. It
selects the configuration with `cmake --build build --config <configuration>`.
The configurations share CMake cache options, but their generated Vulkan
shader and data-graph headers are separate:

| Platform | Build tree | Generated headers |
|----------|------------|-------------------|
| Windows Debug | `build` | `build\Debug\ffx_shaders` and `build\Debug\ffx_graphs` |
| Windows Release | `build` | `build\Release\ffx_shaders` and `build\Release\ffx_graphs` |
| Linux x64 Debug | `build_linux_x64/Debug` | `ffx_shaders` and `ffx_graphs` in the build tree |
| Linux Arm64 Debug | `build_linux_aarch64/Debug` | `ffx_shaders` and `ffx_graphs` in the build tree |
| Android Debug | `build_android_aarch64/Debug` | `ffx_shaders` and `ffx_graphs` in the build tree |

Visual Studio creates the generated-header directories only when a
configuration builds them. Switching from Debug to Release does not require
`--clean`. On Windows, `--clean` resets the shared CMake cache and cleans
the selected configuration without deleting the entire `build` directory.
If `build` contains older per-configuration Visual Studio projects, rename
the directory before the first build to start with a clean layout. SDK
library, layer and unit-test output paths under `bin/` are unchanged.

Windows shared-library unit-test builds copy the SDK DLL beside
`bin/sdk_unit_test.exe`, including when `FFX_OUTPUT_ROOT` points elsewhere,
so running the tests does not require adding that output root to `PATH`.

Relative `FFX_OUTPUT_ROOT` paths in SDK and standalone sample builds are resolved
against the SDK checkout. Native builds use CMake's cached output root when the
option is omitted; `--clean` discards the cached setting. Docker builds default
to `<repo>/bin` on each invocation, so repeat any custom host output root with
`--cmake-arg="-DFFX_OUTPUT_ROOT=<host-path>"`. An empty output-root value selects
the default `bin/` directory. `FFX_OUTPUT_ROOT` paths must not contain `;`
because CMake treats semicolons as list separators. On Linux, Docker builds run
with the current user's
UID, primary GID, and supplementary groups. The output directory must be writable
by that user; fix its permissions or choose another output root if the preflight
check reports an error. CMake source and toolchain paths must match the current
environment; if they change, use `--clean`. When switching from Docker to a
native build, specify a native output root or use `--clean` to avoid reusing a
container-only path from the CMake cache.

Use the repeatable `--cmake-arg` option for values containing spaces, for example
`--cmake-arg="-DFFX_OUTPUT_ROOT=output with spaces"`. Each occurrence is one
exact CMake argument and is appended after the whitespace-separated
`--cmake-args` options. Docker forwarding preserves these argument boundaries.

Release builds omit debug information from SDK and NG layer libraries and
remove the checkout prefix from embedded source paths. Use Debug or
RelWithDebInfo when source-level debugging is required.

## Environment preflight

`build.py` checks prerequisites automatically before cleaning the build tree or
running CMake/Gradle. To check the selected target without configuring, building,
cleaning, or downloading dependencies, run from the SDK root:

```bash
python build.py --check-env -b vk_linux_x64
python build.py --check-env -b vk_android_arm --build-samples
```

The checks cover CMake 3.23 or later, Ninja on Linux/Android targets, the Android
NDK directory and toolchain file, and unfetched Git LFS pointers in data-graph
models and host build tools. `ANDROID_NDK` takes precedence over `NDK_ROOT`.
With `--build-samples`, sample dependency directories and the materialized paths
listed in the sample sparse-checkout manifest must be fetched first;
Android samples also require `JAVA_HOME` to contain both Java and javac from
JDK 21 or later. SDK-only Android builds do not require Java.

Failures return a nonzero exit status and include PowerShell instructions on
Windows or Bash instructions on Linux. For LFS pointers, run `git lfs install`
and `git lfs pull` from the checkout, followed by
`git submodule foreach --recursive git lfs pull` where applicable.

With `--docker --check-env`, checks run inside an **existing local image** with
a read-only checkout mount; no image is built/pulled or output directory created.
A normal `--docker` build prepares the image if needed and runs the same
preflight inside the container. Host CMake/NDK/JDK installations are not checked
in Docker mode.

Passing preflight is not a full build or runtime validation: compilers, Vulkan
SDK/system libraries, Android SDK packages/licenses, network access for Gradle,
and device/layer compatibility still need to meet the documented prerequisites.

## Native builds

Run one command from the repository root:

| Target platform | Command |
|-----------------|---------|
| Windows x64 release | `python build.py -t Release -b vk_windows_x64` |
| Windows x64 debug | `python build.py -t Debug -b vk_windows_x64` |
| Linux x64 release | `python build.py -t Release -b vk_linux_x64` |
| Linux Arm64 release | `python build.py -t Release -b vk_linux_arm --vulkan-lib=path/to/vulkan/lib/for/aarch64` |
| Android Arm64 release | `python build.py -t Release -b vk_android_arm` |
| Android Arm64 debug | `python build.py -t Debug -b vk_android_arm --android-api 33` |

For Linux AArch64, `--vulkan-lib` is forwarded to `CMAKE_PREFIX_PATH`: provide an AArch64 Vulkan installation directory containing the loader library. SDK targets use the bundled Vulkan headers.

For supported sample targets, fetch the sample dependencies before adding `--build-samples`. The [sample guide](../samples/README.md) explains platform prerequisites, Android APK restrictions, dependency setup, and execution.

For display-free sample rendering, use `--offscreen`. This creates no Vulkan
surface or swapchain and preserves positive `--width` and `--height` values,
including sizes below the window minimum of 420 by 320 pixels. The extent must
fit the selected device's image, framebuffer, and viewport limits. The separate
`--headless-surface` option still creates a surface and swapchain using
`VK_EXT_headless_surface`; it is not equivalent to offscreen rendering.

Samples automatically prefer a compatible discrete GPU, then another compatible
device. Selection checks the sample's required Vulkan API, extensions and
features, a shared graphics/compute queue, and presentation support when a
surface is used. An explicit `--gpu <index>` must identify a compatible device;
it is never silently replaced. See the [sample command-line guide](../samples/README.md#general-options)
for the accepted index range, capability details, and bounded execution options.

### Build directories and migration

`build.py` uses one shared Visual Studio tree at `build` for Windows.
Linux and Android native and Docker SDK build trees use
`build_<target-os>_<target-architecture>/<Config>`. `<Config>` is `Debug`,
`Release`, or `RelWithDebInfo`. The target, not the host running the build,
selects the layout:

| Backend | Build tree | Previous build tree |
|---------|------------|---------------------|
| `vk_windows_x64` | `build` (shared across configurations) | `build_windows_x64/<Config>` or `build/<Config>` |
| `vk_linux_x64` | `build_linux_x64/<Config>` | `build_x64/<Config>` |
| `vk_linux_arm` | `build_linux_aarch64/<Config>` | `build_aarch64/<Config>` |
| `vk_android_arm` | `build_android_aarch64/<Config>` | `build_android/<Config>` |

For example, Windows Debug and Release both use `build`, selected with
`--build-type` and forwarded to `cmake --build build --config <Config>`.
Their sample executables are under
`build/samples/app/bin/<lowercase-config>/AMD64/`. Linux x64 Debug uses
`build_linux_x64/Debug`; Linux and Android configurations have separate CMake
trees. Backend option names and SDK library names are unchanged: `aarch64`
in a directory name does not rename the `arm` backend or change its ABI.
These paths describe `build.py`; direct CMake builds, including CI builds,
can select a different tree with `-B`.

To migrate Linux and Android builds, leave existing trees in place and rerun
the same `build.py` command to configure a fresh tree at the new location.
On Windows, if `build` contains older per-configuration Visual Studio projects,
rename it before the first build; an old `build_windows_x64` tree can remain
in place. Do not move or copy an old CMake cache into the new tree: caches and
generated projects contain absolute paths. Update local launch configurations,
scripts, and IDE build directory settings to the new layout.

On Windows with the default multi-config Visual Studio generator, `--clean`
resets the shared CMake cache and cleans the selected configuration without
deleting `build` or the other configurations' output directories. For
single-config generators (Ninja or Unix Makefiles on Linux, Android, or
Windows), `--clean` removes only the selected build tree. You can generate a
single-config Ninja `compile_commands.json` database with
`--export-compile-commands` (defaulting to `build_compile_commands/<BuildType>`
on Windows) and stop after CMake generation with `--configure-only`. `build.py`
does not migrate or remove old trees.
Before manually removing an old tree, inspect its exact path and preserve any
hand-edited files, downloaded dependencies, or unrelated outputs stored there.
Do not delete the repository, source files, submodules, `deps/`, `bin/`, or
`samples/build/` as a migration step. No automatic cleanup of legacy roots is
performed.

These changes affect build-tree layout, not SDK artifact names/ABI, artifact
destinations within `bin/`, or published package layouts. Android samples still
use `samples/build/android_gradle`, with APKs under
`app/build/outputs/apk/` in that Gradle tree.

`FFX_DEBUG` enables debug-only backend and component paths. It defaults to `ON` for Debug builds (or the `Debug` configuration in multi-config generators) and `OFF` for Release and RelWithDebInfo builds. Debug configurations also compile generated SDK shaders without optimization (`-Od` instead of `-Os`), trading runtime shader performance for unoptimized SPIR-V inspection. Override `FFX_DEBUG` across configurations when necessary:

```bash
python build.py -t Debug -b vk_linux_x64 --build-samples --cmake-args="-DFFX_DEBUG=OFF"
```

## Optional shader stages

The default SDK build and shipped prebuilt libraries use fragment shaders for
selectable stages. Build the corresponding compute variants before requesting
them with runtime flags.

| CMake option | Default | What it enables |
|--------------|---------|-----------------|
| `NSS_ENABLE_COMPUTE_JOB_STAGES` | `OFF` | Compute preprocess, low-quality disocclusion mask, and postprocess, plus compute debug view if built. |
| `FRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES` | `OFF` | Compute warp, fill holes, preprocess, and postprocess, plus compute debug view if built. |
| `OPTICALFLOW_ENABLE_COMPUTE_JOB_STAGES` | `OFF` | Compute motion-vector hints for Optical Flow, independently of Frame Interpolation. |
| `NSS_ENABLE_DEBUG_VIEW` | `ON` | NSS fragment debug view and, if NSS compute stages are enabled, its compute variant. |
| `FRAMEINTERPOLATION_ENABLE_DEBUG_VIEW` | `ON` | Frame Interpolation fragment debug view and, if its compute stages are enabled, its compute variant. |

For example, to build all selectable compute variants on Windows:

```powershell
python build.py --clean -t Release -b vk_windows_x64 --cmake-args="-DNSS_ENABLE_COMPUTE_JOB_STAGES=ON -DFRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES=ON -DOPTICALFLOW_ENABLE_COMPUTE_JOB_STAGES=ON"
```

Enabling variants at build time does not select them at runtime. Requesting a
variant that was not built returns `FFX_API_RETURN_ERROR_PARAMETER` in the
public API (`FFX_ERROR_INVALID_ARGUMENT` in the host API), without falling back
to another stage. Required compute-only passes, Vulkan data graphs, capture,
and debug checking are unaffected.

When Frame Interpolation debug view is disabled, its compute selection bit is
ignored at context creation. `FFX_API_FG_CONTEXT_FLAG_ALL_STAGES_COMPUTE`
therefore remains valid with Frame Interpolation compute stages enabled.
Requests to draw the omitted view are ignored with one warning per context;
normal frame generation continues, and unrelated errors are still returned.

When calling the Vulkan backend's `fpGetPermutationBlobByIndex` directly, an
omitted permutation returns `FFX_ERROR_INVALID_ARGUMENT`. Use the returned
blobs only if the call returns `FFX_OK`.

Joint and standalone samples expose the same debug controls and let the SDK
handle requests according to its build options. `NSS_DEBUG_VIEW_MODE` requires
NSS debug view; `NFRU_DEBUG_VIEW=1` is ignored with one warning per context when
FI debug view was not built. Custom SDK archives do not require debug-view
sidecar metadata.

## Docker builds

Docker supports Linux x64, Linux Arm64, and Android Arm64 targets:

```bash
# Linux x64
python build.py --docker -t Release -b vk_linux_x64

# Linux Arm64
python build.py --docker -t Release -b vk_linux_arm

# Android Arm64
python build.py --docker -t Debug -b vk_android_arm --android-api 33
```

Use `--docker-rebuild` to rebuild the default `ngsdk-build:latest` image. Windows x64 is native-only.

You can also skip building the SDK and use the supplied prebuilt libraries in
`prebuilt_binaries/`.

# Integrate the SDK

## Add the SDK to your project

Choose one integration method:

1. **Build from source:** copy the SDK into your project and add it as a CMake subproject:

    ```cmake
    set(FFX_API_BACKEND vk_linux_x64 CACHE STRING "SDK backend")
    add_subdirectory(path/to/ngsdk)
    target_link_libraries(MyGame PRIVATE ngsdk_linux_x64)
    ```

    Select the backend for your target before configuring CMake. The library target is `ngsdk_<os>_<arch>`, for example `ngsdk_windows_x64` or `ngsdk_android_arm`. The target exports `ffx-api/include`; supply compatible Vulkan headers to the application as well.

2. **Use prebuilt libraries:** link the target-platform library from `prebuilt_binaries/` and add `ffx-api/include` and compatible Vulkan headers to your include path. Deploy shared libraries with the application; static integration also needs the component and backend dependencies. See the [NSS guide](NSS/NSS.md) and [NFRU guide](NFRU/NFRU.md) for component-specific runtime asset requirements.

## Include headers

Define `FFX_CPU` before including any SDK header:

```cpp
#define FFX_CPU
#include <ffx_api/ffx_api.hpp>
#include <ffx_api/ffx_api_types.h>
#include <ffx_api/vk/ffx_api_vk.hpp>

// Include only the component headers that your application uses.
#include <ffx_api/ffx_nss.hpp>
#include <ffx_api/ffx_framegeneration.hpp>
```

## Core API

| Function | Purpose |
|----------|---------|
| `ffxCreateContext` | Creates an NSS or NFRU context from a component descriptor and backend descriptor. You need to keep descriptor pointers valid until context destruction. |
| `ffxDestroyContext` | Frees context resources. You need to wait for all GPU work using the context to finish first. |
| `ffxDispatch` | Records the component's GPU work for the current frame. |
| `ffxQuery` | Queries supported information such as physical-device prerequisites, NSS jitter, provider versions, capture status, GPU memory, or build-gated CPU heap data. |
| `ffxConfigure` | Changes supported runtime configuration, such as an NFRU debug view. |

The API returns `ffx::ReturnCode`. You need to treat any result other than `ffx::ReturnCode::Ok` as an error and report it through the message callback supplied during context creation. Component-specific creation, dispatch, query, and configuration descriptors can be found in the [NSS guide](NSS/NSS.md), [NFRU guide](NFRU/NFRU.md), and [dataset capture guide](Capture/Capture.md).

## Enable Vulkan extensions

Enable the extensions required by the component during `VkDevice` creation:

| Extension | NSS | NFRU |
|-----------|:---:|:----:|
| `VK_KHR_synchronization2` | Required | Required |
| `VK_ARM_tensors` | Required | Required |
| `VK_ARM_data_graph` | Required | Required |
| `VK_EXT_shader_replicated_composites` | Required | Required |
| `VK_ARM_data_graph_optical_flow` | - | Required |

You can enable the Arm ML extensions in either of the following ways:

1. **Use `VK_LAYER_ARM_NG`:** a shared-SDK source build with `FFX_BUILD_NGLAYER=ON`
   (the default when `FFX_BUILD_AS_DLL=ON`) places its binary and manifest in `bin/`. If the layer was disabled,
   rebuild with this option enabled or use a prebuilt bundle. A prebuilt bundle
   places the layer library and manifest under
   `prebuilt_binaries/layers/`: `windows_x64/`, `linux_x64/`, or
   `android_arm64/`. Keep the selected manifest beside its matching library.
   On desktop, set `VK_ADD_LAYER_PATH` to that platform directory (or `bin/`
   for a source build), ensure the matching shared SDK library
   (`ngsdk_windows_x64.dll` on Windows or `libngsdk_linux_x64.so` on Linux) is
   discoverable by the OS dynamic loader (for example beside the executable or
   on `PATH` on Windows, or via `LD_LIBRARY_PATH` or RPATH on Linux), and add
   `VK_LAYER_ARM_NG` to `VK_INSTANCE_LAYERS`.
   On Android, package `libVkLayer_arm_NG_android.so` from the Android layer
   directory alongside `libngsdk_android_arm.so` in your application module's `src/main/jniLibs/arm64-v8a/`
   directory. Confirm that `vkEnumerateInstanceLayerProperties` lists
   `VK_LAYER_ARM_NG`, then include it in
   `VkInstanceCreateInfo::ppEnabledLayerNames` and update `enabledLayerCount`
   before calling `vkCreateInstance`. Android discovers the packaged layer SO;
   it does not use the desktop JSON manifest or `VK_ADD_LAYER_PATH` mechanism.
   See the [Android Vulkan layer setup](https://developer.android.com/ndk/guides/graphics/validation-layer#prebuilt-binaries)
   for APK packaging and layer enablement.
   Subject to device
   support and injection conditions, the layer adds Arm ML extensions, feature
   structures, and dependency extensions. It does not provide missing device
   capabilities or override application-provided Arm feature structures.
   See the [layer guide](../layer/README.md) for its injection gates and limits.
2. **Enable extensions in code:** enumerate extension support, enable the required extension names and their dependencies, then enable the required feature bits in the `pNext` chain. Synchronization2 is core in Vulkan 1.3, so its extension name is needed only when using the extension path; its feature must still be enabled.

The following partial pattern checks the component features. It assumes that the application has already selected a Vulkan 1.3 device, enumerated supported extension names, added the data-graph dependencies (`VK_KHR_deferred_host_operations` and either `VK_KHR_maintenance5` or `VK_KHR_extended_flags`) to `applicationExtensions`, and prepared valid queue creation information. Preserve the application's other feature structures. Set `requiresNativeTensorAccess` according to the selected shader path: native access requires `shaderTensorAccess` and suitable `shaderTensorSupportedStages`; buffer-alias paths instead have storage-feature requirements described in the [compatibility matrix](compatibility_matrix.md#device-features). Include optical flow only when creating an NFRU context:

```cpp
std::vector<const char*> extensions = applicationExtensions;
extensions.push_back(VK_ARM_TENSORS_EXTENSION_NAME);
extensions.push_back(VK_ARM_DATA_GRAPH_EXTENSION_NAME);
extensions.push_back(VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME);

if (usingNfru) {
    extensions.push_back(VK_ARM_DATA_GRAPH_OPTICAL_FLOW_EXTENSION_NAME);
}

VkPhysicalDeviceSynchronization2FeaturesKHR synchronization2{
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR};
VkPhysicalDeviceTensorFeaturesARM tensor{
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TENSOR_FEATURES_ARM};
VkPhysicalDeviceDataGraphFeaturesARM dataGraph{
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DATA_GRAPH_FEATURES_ARM};
VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT replicatedComposites{
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_REPLICATED_COMPOSITES_FEATURES_EXT};
VkPhysicalDeviceDataGraphOpticalFlowFeaturesARM opticalFlow{
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DATA_GRAPH_OPTICAL_FLOW_FEATURES_ARM};

VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
supported.pNext = &synchronization2;
synchronization2.pNext = &tensor;
tensor.pNext = &dataGraph;
dataGraph.pNext = &replicatedComposites;
if (usingNfru) {
    replicatedComposites.pNext = &opticalFlow;
}
vkGetPhysicalDeviceFeatures2(physicalDevice, &supported);

VkDeviceCreateInfo deviceCreateInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
deviceCreateInfo.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
deviceCreateInfo.ppEnabledExtensionNames = extensions.data();
deviceCreateInfo.pNext = &synchronization2;

VkDevice device = VK_NULL_HANDLE;
VkResult result = vkCreateDevice(physicalDevice, &deviceCreateInfo, nullptr, &device);
if (result != VK_SUCCESS) {
    // Handle unsupported extensions or an invalid feature configuration.
}
```

Do not treat the above example code as a complete device initializer: merge the dependency names and other required features into the application's configuration before `vkCreateDevice`. NSS and NFRU also have shader-path feature requirements; use the [NSS guide](NSS/NSS.md), [NFRU guide](NFRU/NFRU.md), and [compatibility matrix](compatibility_matrix.md#vulkan-runtime-requirements) to select a supported path.

## Resources and resource states

Every texture or buffer passed to the SDK is represented by an `FfxApiResource` with a native resource handle, description, and current `state`. You need to set the `state` field to the resource's actual Vulkan state when the recorded commands execute. The SDK uses this value as the starting point for barriers between its own passes.

Resource descriptions must match the native allocation's format,
dimensions, mip count, and usage. These are borrowed resources: the SDK does
not take ownership of their images, buffers, or memory. Null resources are
valid only for fields documented as optional.

| Resource role | Compute-only path | Fragment-only path | Mixed fragment/compute path |
|---------------|-------------------|-------------------|-----------------------------|
| Inputs and history such as `color`, `depth`, `motionVectors`, and `outputTm1` | `FFX_API_RESOURCE_STATE_COMPUTE_READ` | `FFX_API_RESOURCE_STATE_PIXEL_READ` | `FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ` when read by both stages |
| Outputs such as `output` and `debugViews` | `FFX_API_RESOURCE_STATE_UNORDERED_ACCESS` | `FFX_API_RESOURCE_STATE_RENDER_TARGET` | Use the state for the stage that writes each output |

NFRU's `ALL_STAGES_COMPUTE` flag selects compute only for selectable stages; fixed downsample passes can remain fragment jobs according to the resolution plan. Inputs read by both those fragment passes and compute passes therefore need `FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ`, even when all selectable stages are set to compute. The NFRU sample uses this combined input state.

For tile-based GPUs, you could prefer eligible fragment paths and render-target outputs. Unnecessary storage-image usage can disable Arm Frame Buffer Compression (AFBC) and increase bandwidth. The component guides provide the required formats, resolutions, coordinate systems, and field-specific state rules.

## Create, dispatch, reset, and destroy a context

Follow this lifecycle for the component you selected:

1. Create an `ffx::CreateBackendVKDesc` from the Vulkan instance, physical device, device, and function pointers.
2. Create the component descriptor: `ffx::CreateContextDescNss` for NSS or `ffx::CreateContextDescFrameGeneration` for NFRU.
3. Call `ffx::CreateContext`.
4. Every frame, populate the component dispatch descriptor with resources in their current Vulkan states, then call `ffx::Dispatch`.
5. Set the dispatch `reset` field after camera cuts, teleports, level loads, or another temporal discontinuity.
6. Wait for GPU work that uses the context to finish, then call `ffx::DestroyContext`.

NFRU requires a prepare dispatch followed by a frame-generation dispatch using the same strictly increasing frame ID. The [NFRU guide](NFRU/NFRU.md) provides the complete sequence and presentation pacing guidance. The [single-module frame pacing integration guide](NFRU/NFRU_Vulkan_Layer_Integration.md) provides a reference integration. The [NSS guide](NSS/NSS.md) provides the required jitter, history, motion-vector, and resource configuration.

### Synchronization and context lifecycle

The SDK records commands into the `VkCommandBuffer` provided at dispatch and inserts barriers only between its own passes. You need to transition resources to the state declared in each `FfxApiResource` and synchronize SDK work with application rendering and presentation using Vulkan semaphores or fences. As described in the lifecycle above, wait for GPU completion before destroying a context.

You need to recreate a context when its maximum render or display resolution, or its creation flags, change.

**Context thread affinity:** Each `ffxContext` instance, including NSS and frame-generation contexts, must be used serially by its owning thread. Calls that operate on the same context, including dispatch, query, configure, and destroy, must not overlap across threads. Different contexts may be used concurrently from different threads, including when they share the same Vulkan device.

## Choosing SDK configuration

Use the following guidance when selecting runtime flags and shader build options for NSS and NFRU:

| Option | Default | When to choose / change | Notes |
|---|---|---|---|
| **NSS Quality Presets** (`qualityMode` in `ffxApiCreateContextDescNss`) | `Quality` (`0` in zero-initialized descriptor) | **Quality:** Use for highest visual fidelity or as a quality baseline (full-resolution preprocess, 36-channel 6x6 dense KPN, Catmull-Rom history).<br>**Balanced:** Recommended starting point for most mobile production targets (half-resolution preprocess, 16-channel 2x2 sparse KPN, retains Catmull-Rom history).<br>**Performance:** Use on tightly frame-time- or bandwidth-limited targets where softer temporal detail is acceptable (same half-res sparse KPN as Balanced, but uses bilinear history). | Recreate the NSS context when changing `qualityMode`. See [NSS Quality Presets](NSS/NSS.md#quality-presets). |
| **FP16 vs. FP32 (`DISABLE_16BIT`)** (`FFX_API_NSS_CONTEXT_FLAG_DISABLE_16BIT` / `FFX_API_FG_CONTEXT_FLAG_DISABLE_16BIT`) | Unset (FP16 preferred when physically supported) | Keep unset (FP16) for normal operation (requires `shaderFloat16`, `storageBuffer16BitAccess`, and `uniformAndStorageBuffer16BitAccess` enabled on `VkDevice`). Set `DISABLE_16BIT` if those Vulkan 16-bit features are not enabled on `VkDevice`, or for A/B precision triage when investigating banding, shimmering, or rounding artifacts. | Setting `DISABLE_16BIT` does not remove `shaderInt16` (or 8-bit storage) requirements and does not change quantized INT8 data-graph execution. |
| **Compile-time `SIMULATE_R11G11B10_BEFORE_WRITE`** (`sdk/include/FidelityFX/gpu/nss/ffx_nss_postprocess.h`) | Disabled (`#ifdef` not defined) | Keep disabled for best performance. Enable at shader compile time only if dark speckles appear in NSS `R11G11B10` HDR output on specific hardware. | Applies only to NSS `R11G11B10` HDR postprocess writes. |

## Diagnostics and memory

By default, the SDK's built-in spdlog sink writes to stderr or to Android Logcat with tag `FFX`. Its `FFX_SDK_LOG_LEVEL` setting defaults to `warn`; set it to `info` before the first SDK call to show informational records. On Android, the `debug.arm.logging.level` system property takes precedence over `FFX_SDK_LOG_LEVEL`.

Build with `-DFFX_ENABLE_SPDLOG=OFF` to omit the local sink and its bundled spdlog and fmt. Both runtime settings then have no effect. Set the host's `fpMessage` callback to receive diagnostics delivered through that channel; messages without a callback are not redirected. Callback delivery is unchanged and is independent of the local sink's level. See [NSS runtime logging](NSS/NSS.md#runtime-logging) and [NFRU runtime logging](NFRU/NFRU.md#runtime-logging) for per-frame logs and CPU timings.

Context-independent prerequisite queries can check `VkPhysicalDevice` support before creating a `VkDevice` or SDK context; component-specific GPU-memory and CPU-heap query descriptors are available after context creation or a successful dispatch. You could use the GPU-memory descriptors after a successful dispatch to query current-frame allocations. The reported GPU-memory values include resources tracked by the effect and backend, but exclude application-owned resources, swapchain allocations, and driver residency. The CPU-heap query reports current and peak CPU heap allocations owned by the effect context. More details can be found in the [NSS queries](NSS/NSS.md#ffxquery) and [NFRU queries](NFRU/NFRU.md#ffxquery).

# ML Emulation Layer for Vulkan

Use the Arm Vulkan ML Emulation Layer when the target device does not natively support `VK_ARM_tensors` and `VK_ARM_data_graph`.

## Download the emulation layer

The repository provides a script that downloads the compatible emulation-layer release from the version listed in [`docs/compatibility_matrix.md`](compatibility_matrix.md) and extracts it under `deps/emulation_layer/`. Run it from the repository root:

```bash
python scripts/download_emulation_layer.py
```

The script detects the host platform automatically. Use the `--platform` option when needed, for example `--platform Windows_AMD64` or `--platform Linux_x86_64`. A manually downloaded compatible package remains supported; in that case, use its installation directory in the environment variables below.

Always put `VK_LAYER_ML_Graph_Emulation` before `VK_LAYER_ML_Tensor_Emulation`. If you also use `VK_LAYER_ARM_NG`, put it before both emulation layers.

## Vulkan Configurator

1. Open the **Vulkan Configurator** included with the Vulkan SDK.
2. Find **VK_LAYER_ML_Graph_Emulation** and select **Enable**.
3. Find **VK_LAYER_ML_Tensor_Emulation** and select **Enable**.
4. If you use `VK_LAYER_ARM_NG`, enable it and place it first in the layer order.

![ML Emulation Layer for Vulkan](images/vulkan_emulation_layer.png "ML Emulation Layer for Vulkan.")

## Environment variables

Set the library and layer paths before starting your application.

On Windows:

```powershell
$emulationLayer = (Resolve-Path "deps\emulation_layer\Windows_AMD64").Path
$env:VK_ADD_LAYER_PATH = "$emulationLayer\bin;$emulationLayer\share\vulkan\explicit_layer.d"
$env:PATH = "$emulationLayer\bin;$env:PATH"
$env:VK_INSTANCE_LAYERS = "VK_LAYER_ML_Graph_Emulation;VK_LAYER_ML_Tensor_Emulation"
```

If you also use `VK_LAYER_ARM_NG`, add the SDK `bin` directory to `VK_ADD_LAYER_PATH` and put `VK_LAYER_ARM_NG` first:

```powershell
$env:VK_ADD_LAYER_PATH = "$PWD\bin;$env:VK_ADD_LAYER_PATH"
$env:VK_INSTANCE_LAYERS = "VK_LAYER_ARM_NG;VK_LAYER_ML_Graph_Emulation;VK_LAYER_ML_Tensor_Emulation"
```

On Linux:

```bash
emulation_layer="$(pwd)/deps/emulation_layer/Linux_x86_64"
export VK_ADD_LAYER_PATH="$emulation_layer/share/vulkan/explicit_layer.d"
export LD_LIBRARY_PATH="$emulation_layer/lib:${LD_LIBRARY_PATH}"
export VK_INSTANCE_LAYERS="VK_LAYER_ML_Graph_Emulation:VK_LAYER_ML_Tensor_Emulation"
```

If you also use `VK_LAYER_ARM_NG`, prepend the SDK `bin` directory to `VK_ADD_LAYER_PATH` and put `VK_LAYER_ARM_NG` first:

```bash
export VK_ADD_LAYER_PATH="$(pwd)/bin:$VK_ADD_LAYER_PATH"
export VK_INSTANCE_LAYERS="VK_LAYER_ARM_NG:VK_LAYER_ML_Graph_Emulation:VK_LAYER_ML_Tensor_Emulation"
```

# Verify your integration

1. Build and run one of the [SDK samples](../samples/README.md) on the target platform.
2. Confirm that the Vulkan validation layers report no resource-state or synchronization errors.
3. Create the component context and check its return code before dispatching.
4. Start with the component guide's recommended resource formats and integration checklist.
5. Follow the [integration troubleshooting guide](integration_troubleshooting.md). For its tile-specific checks, use a build with the [component debug view enabled](#optional-shader-stages).

# Terminology

| Term | Expansion | Meaning in this SDK |
|------|-----------|---------------------|
| **VGF** | Vulkan Graph Format | Binary container format storing serialized neural network data graphs and weights (`sdk/src/backends/vk/data_graphs/*.vgf`) executed via `VK_ARM_data_graph`. |
| **KPN** | Kernel Predicting Network | Neural network architecture used by NSS that predicts per-pixel spatial/temporal reconstruction filter kernels rather than directly regressing RGB values. |
| **TOSA** | Tensor Operator Set Architecture | Standardized tensor operator set (`VK_ARM_data_graph_instruction_set_tosa`) used to express quantized data graphs portably across native hardware and the ML Emulation Layer. |
| **LUT** | Lookup Table | Precomputed table of sampling offsets/weights. NSS uses a static LUT for exact 2x upscaling and a per-dispatch dynamic offset LUT (`GenerateOffsetLut`) for non-2x ratios. |
| **AFBC** | Arm Frame Buffer Compression | Lossless framebuffer compression on Arm Mali and Immortalis GPUs that reduces memory bandwidth when resources avoid unnecessary storage-image (`UNORDERED_ACCESS`) usage. |

# Detailed technical documentation

- [SDK README](../README.md) - component overview, documentation index, related links, and limitations.
- [NSS technical documentation](NSS/NSS.md) - NSS context flags, input resources, jitter, motion vectors, dispatch, and known issues.
- [NFRU technical documentation](NFRU/NFRU.md) - NFRU context flags, prepare/dispatch, resource coordinate systems, and pacing.
- [Single-module frame pacing integration guide](NFRU/NFRU_Vulkan_Layer_Integration.md) - SDK reference implementation for NFRU presentation and frame pacing.
- [NSS and NFRU integration troubleshooting](integration_troubleshooting.md) - symptom index, input validation workflow, debug-view interpretation, and visual examples.
- [VGF custom model replacement guide](vgf_model_replacement.md) - end-to-end workflow for fine-tuning, exporting `.vgf` models, replacing SDK data graphs, syncing quantization constants, and validating runtime behavior.
- [Sample documentation](../samples/README.md) - sample dependencies, build, run, command-line options, and UI controls.

# Useful resources

This document contains information that is specific to this product. See the following resources for other useful information.

Arm documents are available on developer.arm.com/documentation.

Confidential documents are only available to licensees, when logged in. Each document link in the following tables provides direct access to the online version of the document.

Table: Useful resources

| Arm product resources                                                                                                     | Document ID              | Confidentiality  |
| ------------------------------------------------------------------------------------------------------------------------- | ------------------------ | ---------------- |
| [Arm&reg; Moving Mobile Graphics](https://developer.arm.com/community/arm-community-blogs/b/mobile-graphics-and-gaming-blog/posts/moving-mobile-graphics) | Moving Mobile Graphics   | Non-Confidential |
