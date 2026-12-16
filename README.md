# Neural Graphics SDK for Game Engines

The Arm Neural Graphics SDK is a unified neural-rendering software development kit for mobile GPU game engines.

With the Arm Neural Graphics SDK, you can combine neural network inference with Vulkan ML extensions to deliver high image quality and high frame rates. The SDK is derived from [AMD FidelityFX SDK 1.1.3](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) and can be integrated through a Vulkan-only, engine-agnostic API.

## Table of contents

1. [Quick Start](#quick-start)
2. [Component overview](#component-overview)
3. [Documentation](#documentation)
4. [Neural Graphics Development Kit](#neural-graphics-development-kit)
5. [Limitations](#limitations)
6. [License](#license)
7. [Trademarks and copyrights](#trademarks-and-copyrights)

---

## Quick Start

### What NSS and NFRU do for your engine

The SDK provides two independent Vulkan neural-rendering components that integrate into custom game engines:

- **NSS (Neural Super Sampling):** Upscales low-resolution jittered color frames to display resolution using temporal history, depth, and motion vectors.
- **NFRU (Neural Frame Rate Upscaling):** Generates one interpolated frame between consecutive rendered frames using motion vectors and optical flow. NFRU can run standalone at native resolution or be paired after an upscaler such as NSS.

**Out-of-the-box models vs. custom training:** The SDK ships with pre-trained, quantized **VGF** (Vulkan Graph Format) models under `sdk/src/backends/vk/data_graphs/`. Custom engines can integrate and run NSS and NFRU immediately without training a model. [Neural Graphics Model Gym](https://github.com/arm/neural-graphics-model-gym) is optional and only needed if you want to fine-tune weights for your own content.

### Native hardware vs. Vulkan ML Emulation Layer

Both components execute quantized **TOSA** (Tensor Operator Set Architecture) data graphs via `VK_ARM_tensors` and `VK_ARM_data_graph` (plus `VK_ARM_data_graph_optical_flow` for NFRU):

- **Native Arm hardware (mobile):** Runs directly on Arm GPUs and drivers that expose the Arm Vulkan ML extensions natively (for example, Android 16+ devices with Arm Neural Accelerator support).
- **Desktop GPUs without native Arm ML extensions (Windows & Linux):** Use the [Arm ML Emulation Layer for Vulkan](docs/user_guide.md#ml-emulation-layer-for-vulkan) on standard Vulkan 1.3+ GPUs (NVIDIA, AMD, Intel) for development, integration testing, and debugging.

See [Hardware and Emulation Eligibility](docs/compatibility_matrix.md#hardware-and-emulation-eligibility) for tested reference configurations and full Vulkan runtime requirements.

### Build and verify your first sample run

1. **Clone with submodules and Git LFS:**

   ```bash
   git lfs install
   git clone https://github.com/arm/neural-graphics-sdk-for-game-engines.git
   cd neural-graphics-sdk-for-game-engines
   git submodule update --init --recursive
   git lfs pull
   git submodule foreach --recursive git lfs pull
   ```

2. **Fetch sample assets and build:**

   ```bash
   # Linux desktop with X11 (XCB) window; use WAYLAND for Wayland, or omit --cmake-args for headless/D2D
   bash samples/scripts/fetch_sample_dependencies.sh
   python build.py -t Release -b vk_linux_x64 --build-samples --cmake-args="-DVKB_WSI_SELECTION=XCB"
   ```

   For Windows (`vk_windows_x64`), Android, or headless builds, see [Build the Samples](samples/README.md#build-the-samples).

3. **Configure ML emulation on desktop** (skip if your device supports Arm ML extensions natively):

   ```bash
   python scripts/download_emulation_layer.py
   ```

   Then set `VK_ADD_LAYER_PATH`, `LD_LIBRARY_PATH` (or `PATH` on Windows), and `VK_INSTANCE_LAYERS` as shown in [ML Emulation Layer for Vulkan](docs/user_guide.md#ml-emulation-layer-for-vulkan).

4. **Run the NSS sample and verify output:**

   ```bash
   ./build_linux_x64/Release/samples/app/bin/Release/x86_64/vulkan_samples sample nss
   ```

   (For headless/offscreen runs without a display, pass `--headless-surface --hideui` or `--offscreen --hideui`; see [Run the Samples](samples/README.md#run-the-samples).) Compare your output and console logs against the [first-launch reference screenshots and healthy log](samples/README.md#first-launch-verification).

For detailed build, integration, and configuration instructions, see the [User Guide](docs/user_guide.md).

---

## Component overview

Currently, the SDK includes the following components:

| Component | Description | Platforms | Detailed documentation |
|-----------|-------------|-----------|------------------------|
| **NSS** - Neural Super Sampling | Temporal upscaling from render resolution to display resolution using a neural network. | Windows x64, Linux x64/AArch64, Android AArch64 | [NSS guide](docs/NSS/NSS.md) |
| **NFRU** - Neural Frame Rate Upscaling | Frame interpolation that generates one extra frame between rendered frames. | Windows x64, Linux x64/AArch64, Android AArch64 | [NFRU guide](docs/NFRU/NFRU.md) |

> **API layer:** The SDK is derived from AMD FidelityFX SDK 1.1.3 and adds Arm-specific NSS and NFRU descriptors. This is not a drop-in implementation of every upstream FidelityFX effect or backend. Components share one Vulkan backend and can be integrated independently.

---

## Documentation

The following documentation is available:

- [User Guide](docs/user_guide.md) - build and integration instructions, project layout, shared API, resource states, synchronization, lifecycle, diagnostics, memory queries, and terminology.
- [Migration Note](docs/migration_note.md) - check this note when upgrading the SDK for source, ABI, and behavior changes.
- [Compatibility matrix](docs/compatibility_matrix.md) - supported public dependency and tooling versions.
- [NSS technical documentation](docs/NSS/NSS.md) - NSS context flags, resource contracts, jitter, motion vectors, dispatch, and debug views.
- [NFRU technical documentation](docs/NFRU/NFRU.md) - NFRU context flags, prepare/dispatch flow, resource coordinate systems, and presentation pacing.
- [Dataset capture guide](docs/Capture/Capture.md) - capture runtime NSS and NFRU data for offline replay and validation.
- [NFRU Vulkan Layer integration](docs/NFRU/NFRU_Vulkan_Layer_Integration.md) - Android integration for NFRU presentation, frame pacing, and UI composition.
- [VGF custom model replacement guide](docs/vgf_model_replacement.md) - train/quantize models in Model Gym, export `.vgf`, replace models in the SDK, sync quantization constants, and verify end-to-end.
- [NSS and NFRU integration troubleshooting](docs/integration_troubleshooting.md) - symptom-based input validation, debug-view interpretation, and visual examples.
- [Sample documentation](samples/README.md) - sample dependency setup, build, run, and configuration instructions.
- [Unit test guide](unit_test/README.md) - build and run unit tests for backend + component validation on linux/windows.
- [Agent workflows](.agents/README.md) **(Experimental)** - sample execution, focused tests, dataset diagnostics, replay, and integration debugging.

---

## Neural Graphics Development Kit

The Neural Graphics SDK is part of the broader Neural Graphics Development Kit. The stack below links to each product or its documentation.

| Neural Graphics Development Kit |
|:------------------------------:|
| [Game Engine Plugins](https://github.com/arm/neural-graphics-for-unreal) |
| **[Neural Graphics SDK for Game Engines](https://github.com/arm/neural-graphics-sdk-for-game-engines) — (this repository)** |
| [Vulkan Emulation Layer on PC](https://github.com/arm/ai-ml-emulation-layer-for-vulkan) |
| Neural Graphics Models — [NSS](https://huggingface.co/Arm/neural-super-sampling) / [NFRU](https://huggingface.co/Arm/neural-frame-rate-upscaling) on Hugging Face |
| [Neural Graphics Model Gym](https://github.com/arm/neural-graphics-model-gym) |
| [Dataset capture](https://github.com/arm/neural-graphics-data-capture-for-unreal) / [Debug and Optimization tools](https://developer.arm.com/tools-and-software/arm-performance-studio) |
| [Documentation and Resources](#additional-documentation-and-resources) |


---

### Additional Documentation and Resources

- [Arm Neural technology](https://www.arm.com/technologies/neural-technology) - overview of Arm Neural technology.
- [Arm Neural technology developer resources](https://developer.arm.com/mobile-graphics-and-gaming/neural-technology) - Neural technology information and resources on the Arm Developer website.

---

## Limitations

The SDK currently has the following limitations:

- **Vulkan only.** DirectX and Metal backends are not provided.
- **Quantized data graphs only.** Both NSS and NFRU require quantized models.
- **Application-owned synchronization.** The SDK does not synchronize work outside its recorded commands.

---

## License

The Arm Neural Graphics SDK software in this repository is licensed under the [MIT License](LICENSES/MIT.txt).

The [Arm Neural Graphics SDK Developer Guide](docs/user_guide.md) is not licensed under the MIT License.

The [Arm Neural Graphics SDK Developer Guide](docs/user_guide.md) is licensed separately under the Creative Commons Attribution-NoDerivatives 4.0 International License (CC BY-ND 4.0): https://creativecommons.org/licenses/by-nd/4.0/. You can refer to [CC-BY-ND 4.0](LICENSES/CC-BY-ND-4.0.txt).

The VGF model files under `sdk/src/backends/vk/data_graphs/` are licensed under the
[Arm AI Model Community License v1.0 (PRE-1154)](https://huggingface.co/Arm/neural-frame-rate-upscaling/blob/main/Arm_AI_Model_Community_License_v1_0_PRE-1154.pdf).

Copyright © 2025-2026 Arm Limited.

Except for the rights expressly granted under that license, Arm reserves all rights in the Developer Guide.

No patent or trademark rights are granted by that license.

The MIT License applying to the Arm Neural Graphics SDK software does not apply to the Developer Guide.

---

## Trademarks and copyrights

AMD is a trademark of Advanced Micro Devices, Inc.

AMD FidelityFX™ is a trademark of Advanced Micro Devices, Inc.

Arm® is a registered trademark of Arm Limited (or its subsidiaries) in the US and/or elsewhere.

Vulkan is a registered trademark and the Vulkan SC logo is a trademark of the Khronos Group Inc.

Visual Studio and Windows are registered trademarks or trademarks of Microsoft Corporation in the US and/or elsewhere.
