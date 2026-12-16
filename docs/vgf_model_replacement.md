<!--
SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
SPDX-License-Identifier: MIT
-->

# End-to-End VGF Custom Model Replacement Workflow

This guide explains how to train or fine-tune a quantized neural graphics model
using public tools, export it as a Vulkan Graph Format (`.vgf`) file, replace
or register it inside the Arm Neural Graphics SDK, rebuild the
embedded data-graph headers, and verify the updated model end-to-end.

## Table of Contents

- [End-to-End VGF Custom Model Replacement Workflow](#end-to-end-vgf-custom-model-replacement-workflow)
  - [Table of Contents](#table-of-contents)
  - [1. Overview and Entry Criteria](#1-overview-and-entry-criteria)
    - [When to customize vs. use built-in models](#when-to-customize-vs-use-built-in-models)
    - [Prerequisites and public tooling](#prerequisites-and-public-tooling)
  - [2. End-to-End Workflow Overview](#2-end-to-end-workflow-overview)
    - [Model Gym training, QAT, and VGF export](#model-gym-training-qat-and-vgf-export)
  - [3. SDK Model Integration and Technical Contracts](#3-sdk-model-integration-and-technical-contracts)
    - [3.1 VGF file locations and blob registration](#31-vgf-file-locations-and-blob-registration)
    - [3.2 Build-time conversion (`compile_data_graphs` and `Model_Parser`)](#32-build-time-conversion-compile_data_graphs-and-model_parser)
    - [3.3 Runtime reflection, shape inference, and tensor contracts](#33-runtime-reflection-shape-inference-and-tensor-contracts)
    - [3.4 Quantization metadata coupling](#34-quantization-metadata-coupling)
  - [4. Worked End-to-End Replacement and Verification Example](#4-worked-end-to-end-replacement-and-verification-example)
    - [Step 1: Back up and replace the target `.vgf` file](#step-1-back-up-and-replace-the-target-vgf-file)
    - [Step 2: Rebuild the SDK and unit tests (verify `Model_Parser` regeneration)](#step-2-rebuild-the-sdk-and-unit-tests-verify-model_parser-regeneration)
    - [Step 3: Configure the Arm ML Emulation Layer (desktop PCs without native Vulkan ML)](#step-3-configure-the-arm-ml-emulation-layer-desktop-pcs-without-native-vulkan-ml)
    - [Step 4: Run focused `sdk_unit_test` checks and inspect tensor logs](#step-4-run-focused-sdk_unit_test-checks-and-inspect-tensor-logs)
    - [Step 5: Run `vulkan_samples` or offline dataset replay](#step-5-run-vulkan_samples-or-offline-dataset-replay)
  - [5. Troubleshooting and Common Failure Modes](#5-troubleshooting-and-common-failure-modes)

---

## 1. Overview and Entry Criteria

The SDK ships prebuilt quantized `.vgf` models for **NSS** (Neural Super
Sampling) and **NFRU** (Neural Frame Rate Upscaling) under
`sdk/src/backends/vk/data_graphs/`, and
publishes the corresponding checkpoints and model cards on Hugging Face:

- [Arm/neural-super-sampling](https://huggingface.co/Arm/neural-super-sampling)
- [Arm/neural-frame-rate-upscaling](https://huggingface.co/Arm/neural-frame-rate-upscaling)

### When to customize vs. use built-in models

| Scenario | Recommended path | SDK code changes required |
|---|---|---|
| Standard game rendering matching SDK tone/exposure/motion conventions | Use the built-in prebuilt `.vgf` models as-is | None |
| Fine-tuning weights on game-specific content while preserving the same network I/O layout and quantization `scale`/`zero_point` | **In-place `.vgf` replacement** (overwrite the target `.vgf` filename) | None (rebuild only) |
| Fine-tuning or QAT that changes input/output `scale` or `zero_point`, or adding a new `.vgf` filename | **Replace/register `.vgf` + sync quantization constants** (and blob accessors if renamed) | Update shader/host quantization constants and optionally `*_shaderblobs.cpp` |
| Changing tensor ranks, channel counts, spatial ratios, or binding slots | **Full component + shader adaptation** beyond drop-in replacement | Update component tensor descriptors, preprocess/postprocess shaders, and blob accessors |

### Prerequisites and public tooling

All steps in this guide rely exclusively on public repositories and tools:

- **Arm Neural Graphics SDK prerequisites**: see
  [User Guide — Before you begin](user_guide.md#before-you-begin) and
  [Compatibility Matrix — Build Tool Versions](compatibility_matrix.md#build-tool-versions)
  (`Git`, `Git LFS`, `Python 3`, `CMake 3.23–3.31`, `Ninja`, `Vulkan SDK >= 1.4.350.0`).
- **Arm ML Emulation Layer for Vulkan (`v0.11.0`)**: required when testing on
  desktop GPUs without native `VK_ARM_tensors` and `VK_ARM_data_graph`
  support; see [User Guide — ML Emulation Layer for Vulkan](user_guide.md#ml-emulation-layer-for-vulkan).
- **[Neural Graphics Model Gym](https://github.com/arm/neural-graphics-model-gym)**:
  Python toolkit (`ng-model-gym`, Python `3.11–3.13`) for training,
  fine-tuning, quantization-aware training (QAT), and ExecuTorch VGF export.
  Note that Model Gym's `nss-v1` template matches the SDK's NSS `1.0.1`
  data-graph contract, whereas Model Gym's `nfru-v1` template exports an NFRU v1
  single-output graph that is **not** drop-in compatible with the SDK's NFRU
  `2.0.0` two-output half-resolution contract (see
  [Section 2](#model-gym-training-qat-and-vgf-export) and
  [Section 3.3](#33-runtime-reflection-shape-inference-and-tensor-contracts)).
  Model Gym uses CUDA by default for training and Slang preprocessing; setting
  `model.processing_backend` to `"torch"` in the Model Gym config enables
  CPU-only export for NSS-v1.
- **[Dataset Capture Guide](Capture/Capture.md)** and
  **[Neural Graphics Data Capture for Unreal](https://github.com/arm/neural-graphics-data-capture-for-unreal)**:
  optional public capture tools for creating training/evaluation datasets and
  running offline SDK replay.

---

## 2. End-to-End Workflow Overview

| Stage | Purpose | Inputs | Tool / SDK Location | Outputs | Verification check |
|---|---|---|---|---|---|
| **1. Train / Fine-tune** | Adapt NSS or NFRU weights in FP32 | Captured dataset + prebuilt checkpoint | `ng-model-gym train` | FP32 checkpoint (`*.pt`) | Evaluation metrics (`PSNR`, `tPSNR`, `SSIM`, etc.) improve or hold |
| **2. QAT & VGF Export** | Quantize to INT8 and lower to VGF | FP32 checkpoint + calibration/train data | `ng-model-gym qat` + `ng-model-gym export --export-type=qat_int8` | `<model>.vgf` + `*-metadata.json` (`SINT` and `SNORM` `scale`/`zero_point`) | Non-empty `.vgf` and metadata JSON in `output.export.vgf_output_dir` |
| **3. Place / Register `.vgf`** | Put exported `.vgf` into SDK | Exported `.vgf` | `sdk/src/backends/vk/data_graphs/{nss,nfru}/` (+ `*_shaderblobs.cpp` if renamed) | Updated `.vgf` on disk (with current `mtime`) | File is a binary `.vgf`, not a Git LFS pointer |
| **4. Sync Quantization & Contracts** | Match SDK constants to exported I/O metadata | `*-metadata.json` (`inputs` / `outputs`) | `ffx_nss_preprocess.h`, `ffx_nss_postprocess.h`, or `ffx_frameinterpolation.cpp` | Matching `scale` / `zero_point` constants | Input/output tensor channels, formats, bindings, and quant constants match |
| **5. Rebuild SDK** | Convert `.vgf` to C headers and compile | Updated `.vgf` + CMake build | `python build.py ...` (`compile_data_graphs()` + `Model_Parser`) | `<build_dir>/ffx_graphs/<stem>{,_graph_0,_constants}.h` + binaries in `bin/` | Build log shows `Model_Parser` ran on the updated `.vgf` |
| **6. Validate Runtime & Quality** | Verify pipeline creation, dispatch, and visual output | Built `sdk_unit_test` / `vulkan_samples` | `run_test_on_emulation_layer.py`, `vulkan_samples` | Passing unit tests, shape logs, rendered/replayed EXRs | `FFX_SDK_LOG_LEVEL=info` confirms expected tensor ranks/shapes; zero visual/quant artifacts |

### Model Gym training, QAT, and VGF export

Follow the [Model Gym Usage Guide](https://github.com/arm/neural-graphics-model-gym/blob/main/docs/usage.md)
to generate a config and run fine-tuning, QAT, and export:

```bash
# 1. Generate a configuration template (nss-v1)
ng-model-gym init nss-v1

# 2. Edit nss-v1_config.json to set dataset paths, quality ("high", "mid", or "low"),
#    and output.export.vgf_output_dir (keep output.export.dynamic_shape = true).

# 3. Fine-tune from a Hugging Face checkpoint (or local *.pt)
ng-model-gym -c nss-v1_config.json train --finetune @neural-super-sampling/nss_v1_0_1_high_fp32.pt

# 4. Run Quantization-Aware Training (QAT) from the fine-tuned FP32 checkpoint
ng-model-gym -c nss-v1_config.json qat --finetune ./output/checkpoints/nss-v1/fp32/<checkpoint>.pt

# 5. Export the QAT INT8 model to VGF
ng-model-gym -c nss-v1_config.json export \
    --model-path ./output/checkpoints/nss-v1/qat/<qat_checkpoint>.pt \
    --export-type=qat_int8
```

Use `--export-type=ptq_int8` if performing post-training quantization instead
of QAT (`--export-type=qat_int8` only accepts QAT checkpoints).

> [!IMPORTANT]
> **NFRU v1 vs. SDK NFRU `v2.0.0` compatibility:** Model Gym's `nfru-v1`
> template exports a **single** full-resolution 4-channel output tensor and does
> not emit an inpaint gate tensor. In contrast, this SDK's built-in
> `nfru_v2_0_0_int8.vgf` pipeline requires **two** half-resolution outputs
> (`Resource_1_output` `[1, H/2, W/2, 4]` params and `Resource_2_output`
> `[1, H/2, W/2, 1]` gate; see [Section 3.3](#33-runtime-reflection-shape-inference-and-tensor-contracts)).
> Therefore, a `.vgf` exported directly from `nfru-v1` is not a drop-in
> replacement for `nfru_v2_0_0_int8.vgf`—replacing the NFRU graph requires a
> v2-compatible two-output half-resolution `.vgf` (or adapting the Model Gym
> model and SDK NFRU shaders/component setup to match).

During quantized export, Model Gym invokes ExecuTorch with `VgfPartitioner` and
writes two artifacts to `output.export.vgf_output_dir`:

1. **The `.vgf` binary**: contains the lowered TOSA INT8 SPIR-V graph module and
   quantized weights (excluding shader preprocessing and postprocessing).
2. **`<model_key>-<EXPORT_TYPE>-metadata.json`**: records extracted input and
   output quantization parameters in both `SINT` (`[-128, 127]`) and `SNORM`
   (`[-1.0, 1.0]` over `[-127, 127]`) representations:

   ```json
   {
       "inputs": {
           "<tensor_name>": {
               "SINT":  { "scale": 0.003912401385605335, "zero_point": -128 },
               "SNORM": { "scale": ..., "zero_point": ... }
           }
       },
       "outputs": {
           "<tensor_name>": {
               "SINT":  { "scale": ..., "zero_point": ... },
               "SNORM": { "scale": ..., "zero_point": ... }
           }
       }
   }
   ```

Keep this metadata file alongside your exported `.vgf`—you will need it in
[Section 3.4](#34-quantization-metadata-coupling).

---

## 3. SDK Model Integration and Technical Contracts

### 3.1 VGF file locations and blob registration

The SDK stores data graphs in component subdirectories under
`sdk/src/backends/vk/data_graphs/`:

| Component | Quality Mode / Role | Built-in `.vgf` Path | Blob Accessor Symbol |
|---|---|---|---|
| **NSS** | `Quality` (HQ) | `sdk/src/backends/vk/data_graphs/nss/nss_v1_0_1_high_int8.vgf` | `g_nss_v1_0_1_high_int8_Info` |
| **NSS** | `Balanced` / `Performance` (Mid/Low) | `sdk/src/backends/vk/data_graphs/nss/nss_v1_0_1_mid_low_int8.vgf` | `g_nss_v1_0_1_mid_low_int8_Info` |
| **NFRU** | Frame Interpolation (`v2.0.0`) | `sdk/src/backends/vk/data_graphs/nfru/nfru_v2_0_0_int8.vgf` | `g_nfru_v2_0_0_int8_Info` |

You can integrate a custom `.vgf` in two ways:

1. **In-place replacement (same filename)**:
   - Overwrite one of the three `.vgf` paths above with your exported `.vgf`.
   - No blob-registration edits (`*_shaderblobs.cpp`) are needed. If your
     re-exported model changed any input/output quantization `scale` or
     `zero_point`, still update the hardcoded SDK constants described in
     [Section 3.4](#34-quantization-metadata-coupling) before rebuilding.
   - Ensure the new `.vgf` file's modification time
     (`mtime`) is newer than any existing `ffx_graphs/<stem>.h` header (or pass
     `--clean` to `build.py`).
2. **New filename registration**:
   - Place `<custom_name>.vgf` inside `sdk/src/backends/vk/data_graphs/nss/` or
     `sdk/src/backends/vk/data_graphs/nfru/`.
   - **Use underscores (`_`), not hyphens (`-`), in `<custom_name>`:**
     `Model_Parser` replaces `-` with `_` when writing `<stem>.h`, whereas
     `compile_data_graphs()` in
     `sdk/include/FidelityFX/gpu/CMakeCompileShaders.txt`
     registers the CMake `OUTPUT` path using the unmodified stem (`NAME_WLE`).
     A hyphenated `.vgf` filename causes CMake's declared output file to stay
     missing on disk, triggering `Model_Parser` on every incremental build.
   - Update the corresponding blob accessor:
     - **NSS**: edit `sdk/src/backends/shared/blob_accessors/ffx_nss_shaderblobs.cpp`
       to `#include <<stem>.h>` and copy `g_<stem>_Info` in the
       `FFX_NSS_PASS_DATA_GRAPH` branch of `nssGetPermutationBlobByIndex()`.
     - **NFRU**: edit `sdk/src/backends/shared/blob_accessors/ffx_frameinterpolation_shaderblobs.cpp`
       to `#include <<stem>.h>` and copy `g_<stem>_Info` in the
       `FFX_FRAMEINTERPOLATION_PASS_NFRU_INTERPOLATION` branch of
       `frameInterpolationGetPermutationBlobByIndex()`.
   - Re-run CMake configuration (or pass `--clean` to `build.py`):
     `sdk/include/FidelityFX/gpu/nss/CMakeCompileNSSShaders.txt`
     and
     `sdk/include/FidelityFX/gpu/frameinterpolation/CMakeCompileFrameinterpolationShaders.txt`
     discover `.vgf` files via `file(GLOB ...)` without `CONFIGURE_DEPENDS`, so
     an incremental build without reconfiguring will not pick up newly added
     filenames.

### 3.2 Build-time conversion (`compile_data_graphs` and `Model_Parser`)

During CMake configuration, the component shader scripts call
`compile_data_graphs()` in
`sdk/include/FidelityFX/gpu/CMakeCompileShaders.txt`,
which registers a custom command invoking the prebuilt
`VGF_PARSER_EXECUTABLE`:

- Linux: `sdk/tools/binary_store/Model_Parser`
- Windows: `sdk/tools/binary_store/Model_Parser.exe`
- Source: `sdk/tools/ffx_model_parser/src/ffx_model_parser.cpp`

For each `<stem>.vgf` (with any hyphens replaced by underscores in emitted
symbols), `Model_Parser`
validates the VGF header (`mlsdk_decoder_is_header_valid()` and
`mlsdk_decoder_is_header_compatible()`) and emits three headers into the build
tree's `ffx_graphs/` directory (for example `build_linux_x64/Release/ffx_graphs/`
on Linux or `build/Release/ffx_graphs/` on Windows):

| Generated file | Contents |
|---|---|
| `<stem>.h` | Defines `<stem>_Info` and the static `g_<stem>_Info` instance referencing the graph and constant arrays |
| `<stem>_graph_0.h` | Graph entry point (`"graph_partition_0"`), SPIR-V bytecode, and input/output tensor reflection metadata (names, sets, bindings, Vulkan formats, dimensions) |
| `<stem>_constants.h` | Constant IDs, formats, shapes, sparsity dimensions, and raw byte arrays for model weights |

**Current `Model_Parser` constraints:**

- **Single graph module only**: `writeHeaderFile()` hardcodes module index `0`
  (`g_<stem>_graph_0_*`). Multi-segment VGFs are not supported by the SDK.
- **Compute modules are ignored**: `mlsdk_decoder_module_type_compute` entries
  are parsed and discarded; the model must lower to a single graph module.
- **Working-directory `.spv` side effect**: `writeGraph()` also writes
  `<stem>_graph_0.spv` into the current working directory (`CMAKE_BINARY_DIR`
  during SDK builds). You can disassemble this SPIR-V file with `spirv-dis`
  from the Vulkan SDK when diagnosing graph or shape-inference failures.
- **Git LFS dependency**: `Model_Parser[.exe]` and the built-in `.vgf` files
  are stored in Git LFS. Ensure `git lfs pull` has been run before building.

### 3.3 Runtime reflection, shape inference, and tensor contracts

At context creation, the Vulkan backend (`CreateDataGraphPipelineVK()` in
`sdk/src/backends/vk/ffx_vk.cpp`) consumes
the embedded `FfxDataGraphBlob` as follows:

1. **Resource naming and descriptor set assumption**:
   `ffx_model_parser.cpp` constructs tensor names as
   `Resource_<bindingId>_input` and `Resource_<bindingId>_output`, and
   `GetInputShapes()` / `CreateDataGraphPipelineVK()` assume all graph tensors
   belong to **descriptor set `0`**.
2. **Dynamic spatial shape inference (`GetInputShapes` + `RunShapeInference`)**:
   - `GetInputShapes()` forces `dim[0] = 1` (batch = 1) and replaces each
     dynamic input dimension (`<= 0`, emitted as `INT64_MIN` for dynamic
     `TOSA` axes) in **NHWC** order with `(dataGraphHeight, dataGraphWidth)`.
   - `RunShapeInference()` runs `SPIRV-Tools`
     `spvOptimizerRegisterGraphShapePass` to propagate concrete shapes to all
     output tensors, creates a `VkShaderModule`, builds `VkTensorDescriptionARM`
     descriptors (with `VK_TENSOR_TILING_LINEAR_ARM` for weights and
     `GetTensorTiling(bufferAliased)` for I/O tensors), and calls
     `vkCreateDataGraphPipelinesARM` and `vkCreateDataGraphPipelineSessionARM`.
3. **Component-side tensor contracts**:
   The NSS and NFRU components bind resources by literal tensor name and allocate
   tensor storage using hardcoded channel counts and spatial ratios. Your custom
   `.vgf` **must** match the target contract below:

| Component / Mode | Binding Name | Set / Binding | Role | Format | Layout & Shape (NHWC) | Packing / Semantics |
|---|---|---|---|---|---|---|
| **NSS Quality** | `Resource_0_input` | `0` / `0` | Input | `VK_FORMAT_R8_SINT` (`14`) | `[1, H, W, 12]`, `H×W = align8(renderSize)` | `history.rgb` (0..2), `colour.rgb` (3..5), `motion_detector` (6), `feedback.rgba` (7..10), `luma_derivative` (11) |
| **NSS Quality** | `Resource_1_output` | `0` / `1` | Output (KPN) | `VK_FORMAT_R8_SINT` (`14`) | `[1, H/4, W/4, 36]` | Dense 6×6 kernel weights (`kKpnChannels = 36`) |
| **NSS Quality** | `Resource_2_output` | `0` / `2` | Output (Feedback) | `VK_FORMAT_R8_SINT` (`14`) | `[1, H, W, 4]` | Temporal feedback (sampled via SNORM image alias) |
| **NSS Balanced / Performance** | `Resource_0_input` | `0` / `0` | Input | `VK_FORMAT_R8_SINT` (`14`) | `[1, H, W, 12]`, `H×W = align8(renderSize / 2)` | Same 12-channel layout at half render resolution |
| **NSS Balanced / Performance** | `Resource_1_output` | `0` / `1` | Output (KPN) | `VK_FORMAT_R8_SINT` (`14`) | `[1, H/4, W/4, 16]` | Sparse 2×2 kernel weights (`kKpnChannels = 16`, `NSS_USE_SPARSE_2X2_FILTER=1`) |
| **NSS Balanced / Performance** | `Resource_2_output` | `0` / `2` | Output (Feedback) | `VK_FORMAT_R8_SINT` (`14`) | `[1, H, W, 4]` | Temporal feedback (sampled via SNORM image alias) |
| **NFRU (`v2.0.0`)** | `Resource_0_input` | `0` / `0` | Input | `VK_FORMAT_R8_SINT` (`14`) | `[1, H, W, 16]`, `H×W = align8(preprocessLane)` | `rgb_m1_warp_mv.rgb` (0..2), `rgb_p1_warp_mv.rgb` (3..5), `rgb_m1_warp_flow.rgb` (6..8), `rgb_p1_warp_flow.rgb` (9..11), `depth` + `dis_mask` (12..15) |
| **NFRU (`v2.0.0`)** | `Resource_1_output` | `0` / `1` | Output (Params) | `VK_FORMAT_R8_SINT` (`14`) | `[1, H/2, W/2, 4]` | 4 candidate blend weights before softmax (SNORM image alias) |
| **NFRU (`v2.0.0`)** | `Resource_2_output` | `0` / `2` | Output (Gate) | `VK_FORMAT_R8_SINT` (`14`) | `[1, H/2, W/2, 1]` | Per-pixel inpaint gate (SNORM image alias) |

See [NSS Quality Presets](NSS/NSS.md#quality-presets) and
[NFRU Internal Resolution Capping](NFRU/NFRU.md#internal-resolution-capping) for
how `dataGraphSize` and `preprocessLane` / `paddedTensorLane` are derived.

### 3.4 Quantization metadata coupling

> [!WARNING]
> **Critical silent-failure hazard:** The SDK does **not** read tensor
> `scale` or `zero_point` values from `.vgf` files at runtime. Instead,
> quantization parameters are hardcoded in GPU shader headers (NSS) and host
> constant-buffer initialization (NFRU).
>
> If you replace a `.vgf` with a model whose input or output `scale` /
> `zero_point` changed and do **not** update the matching SDK constants, the
> build, pipeline creation, and inference will still succeed—but the rendered
> output will silently degrade (color shifts, blown highlights, crushed blacks,
> or temporal ghosting).

The GPU shaders use the following helpers in
`sdk/include/FidelityFX/gpu/nss/ffx_nss_common_glsl.h`
and
`sdk/include/FidelityFX/gpu/frameinterpolation/ffx_frameinterpolation_common.h`:

```glsl
// quant_params.x = 1.0 / scale, quant_params.y = zero_point
int8_t Quantize(half f, half2 quant_params) {
    return int8_t(clamp(round(f * quant_params.x + quant_params.y), half(-128.HF), half(127.HF)));
}

// quant_params.x = scale, quant_params.y = zero_point
half Dequantize(half i, half2 quant_params) {
    return (i - quant_params.y) * quant_params.x;
}
```

When an output tensor is read through an `SNORM` image alias (such as NSS
`Resource_2_output` feedback or NFRU `Resource_1_output` / `Resource_2_output`),
Vulkan normalizes signed 8-bit values `[-127, 127]` into `[-1.0, 1.0]`. Use the
**`SNORM`** `{scale, zero_point}` values from Model Gym's
`*-metadata.json` for those `SNORM` parameters, and the **`SINT`** values for
direct `R8_SINT` tensor reads/writes:

| Component | File & Line / Symbol | Constants to update from `*-metadata.json` |
|---|---|---|
| **NSS Preprocess** | `sdk/include/FidelityFX/gpu/nss/ffx_nss_preprocess.h` (`kPreprocessQuant`, `kPreprocessDequant`, `kTemporalFeedbackQuant`) | `kPreprocessQuant = half2(1.0 / input_SINT.scale, input_SINT.zero_point)`; `kPreprocessDequant = half2(input_SINT.scale, input_SINT.zero_point)`; `kTemporalFeedbackQuant = half2(feedback_SNORM.scale, feedback_SNORM.zero_point)`. Note separate `#if NSS_USE_SPARSE_2X2_FILTER` branches for Mid/Low vs. High. |
| **NSS Postprocess** | `sdk/include/FidelityFX/gpu/nss/ffx_nss_postprocess.h` (`kKpnChannels`, `kKpnQuant`, `kTemporalQuant`) | `kKpnQuant = half2(kpn_SINT.scale, kpn_SINT.zero_point)`; `kTemporalQuant = half2(temporal_SNORM.scale, temporal_SNORM.zero_point)`. |
| **NFRU Host Constants** | `sdk/src/components/frameinterpolation/ffx_frameinterpolation.cpp` (`_QuantParamsSINT`, `_QuantParamsSNORM`, `_QuantParamsGateSNORM`) | `.xy` = `(1.0 / input_SINT.scale, input_SINT.zero_point)` (or `input_SNORM`); `.zw` = `(output_SINT.scale, output_SINT.zero_point)` / `(output_SNORM.scale, output_SNORM.zero_point)` for params (`Resource_1_output`) and gate (`Resource_2_output`). |

---

## 4. Worked End-to-End Replacement and Verification Example

This section walks through replacing `nss_v1_0_1_high_int8.vgf` in place,
verifying `Model_Parser` header regeneration, and running `sdk_unit_test` on
Linux x64 (with equivalent Windows x64 commands noted).

### Step 1: Back up and replace the target `.vgf` file

From the repository root, ensure LFS assets are present, back up the original
`.vgf`, and copy your exported `.vgf` over the target path:

**Linux / bash:**

```bash
git lfs pull
cp sdk/src/backends/vk/data_graphs/nss/nss_v1_0_1_high_int8.vgf /tmp/nss_v1_0_1_high_int8.vgf.bak
cp /path/to/exported/nss_custom_high_int8.vgf sdk/src/backends/vk/data_graphs/nss/nss_v1_0_1_high_int8.vgf
touch sdk/src/backends/vk/data_graphs/nss/nss_v1_0_1_high_int8.vgf
```

**Windows PowerShell:**

```powershell
git lfs pull
Copy-Item sdk\src\backends\vk\data_graphs\nss\nss_v1_0_1_high_int8.vgf $env:TEMP\nss_v1_0_1_high_int8.vgf.bak
Copy-Item C:\path\to\exported\nss_custom_high_int8.vgf sdk\src\backends\vk\data_graphs\nss\nss_v1_0_1_high_int8.vgf
(Get-Item sdk\src\backends\vk\data_graphs\nss\nss_v1_0_1_high_int8.vgf).LastWriteTime = Get-Date
```

Updating the timestamp (`touch` / `LastWriteTime`) ensures incremental CMake
builds re-run `Model_Parser` even if the exported file had an older timestamp
from an archive.

If your exported `*-metadata.json` reports different `scale` or `zero_point`
values from the built-in defaults, update the corresponding SDK quantization
constants per [Section 3.4](#34-quantization-metadata-coupling) before
rebuilding.

### Step 2: Rebuild the SDK and unit tests (verify `Model_Parser` regeneration)

Build the SDK and `sdk_unit_test`:

```bash
# Linux x64
python3 build.py -t Release -b vk_linux_x64 --cmake-args="-DUNIT_TEST=ON -DFFX_CAPTURE_ENABLED=ON"
```

```powershell
# Windows x64
python build.py -t Release -b vk_windows_x64 --cmake-args="-DUNIT_TEST=ON -DFFX_CAPTURE_ENABLED=ON"
```

Confirm that `Model_Parser` executed on the replaced `.vgf` and generated the
updated headers in `ffx_graphs/`:

```text
.../Model_Parser -output=".../build_linux_x64/Release/ffx_graphs/" .../sdk/src/backends/vk/data_graphs/nss/nss_v1_0_1_high_int8.vgf
```

Inspect `build_linux_x64/Release/ffx_graphs/nss_v1_0_1_high_int8_graph_0.h` (or
`build\Release\ffx_graphs\nss_v1_0_1_high_int8_graph_0.h` on Windows) to verify
tensor names, bindings, formats, and channel dimensions before running tests:

```cpp
static const char* g_nss_v1_0_1_high_int8_graph_0_input_tensor_names[] = {  "Resource_0_input", };
static const uint32_t g_nss_v1_0_1_high_int8_graph_0_input_tensor_bindings[] = {  0, };
static const uint32_t g_nss_v1_0_1_high_int8_graph_0_input_tensor_formats[] = {  14, }; // VK_FORMAT_R8_SINT
// dims: [1, INT64_MIN, INT64_MIN, 12]

static const char* g_nss_v1_0_1_high_int8_graph_0_output_tensor_names[] = {  "Resource_1_output", "Resource_2_output", };
static const uint32_t g_nss_v1_0_1_high_int8_graph_0_output_tensor_bindings[] = {  1, 2, };
static const uint32_t g_nss_v1_0_1_high_int8_graph_0_output_tensor_formats[] = {  14, 14, };
// dims[0]: [1, INT64_MIN, INT64_MIN, 36]  (16 for mid/low)
// dims[1]: [1, INT64_MIN, INT64_MIN, 4]
```

If you used a new `.vgf` filename instead of replacing in place, pass `--clean`
to `build.py` after updating `ffx_nss_shaderblobs.cpp` (or
`ffx_frameinterpolation_shaderblobs.cpp`).

### Step 3: Configure the Arm ML Emulation Layer (desktop PCs without native Vulkan ML)

On a desktop workstation without native `VK_ARM_tensors` and
`VK_ARM_data_graph` driver support, download the compatible emulation layer
release:

```bash
python3 scripts/download_emulation_layer.py
python3 unit_test/run_test_on_emulation_layer.py --list-device
```

Verify that your target Vulkan device appears in the device list (for example
`[0] NVIDIA GeForce RTX 4070` or `llvmpipe`). See
[Unit Test Guide](../unit_test/README.md#running-through-python-helper) for
device selection via `SDK_UNIT_TEST_VK_DEVICE` or `--select-device`.

### Step 4: Run focused `sdk_unit_test` checks and inspect tensor logs

Run the NSS or NFRU GPU dispatch tests with `FFX_SDK_LOG_LEVEL=info` and `-v`
so you can verify both execution and inferred tensor shapes:

```bash
# NSS (tests Quality mode upscaling and output pixel changes)
FFX_SDK_LOG_LEVEL=info python3 unit_test/run_test_on_emulation_layer.py -v \
    --test nss_api.dispatch_triangle_upscale_changes_output_pixels

# NFRU (tests frame interpolation dispatch and output pixel changes)
FFX_SDK_LOG_LEVEL=info python3 unit_test/run_test_on_emulation_layer.py -v \
    --test nfru_api.dispatch_triangle_generation_changes_output_pixels
```

For NSS, verify that `CreateDataGraphPipelineVK` logs the expected tensor
bindings, ranks, and dimensions and that the test passes:

```text
[FFX][SDK] info: event=versions sdk_version=1.1.1
[FFX][NSS] info: event=versions nss_version=1.0.1
[FFX][Vulkan] info: Input tensor 0: set=0, binding=0, rank=4, buffer_aliased=1
[FFX][Vulkan] info: 	Dimension[0]: 1
[FFX][Vulkan] info: 	Dimension[1]: 128
[FFX][Vulkan] info: 	Dimension[2]: 128
[FFX][Vulkan] info: 	Dimension[3]: 12
[FFX][Vulkan] info: Output tensor 0: set=0, binding=1, rank=4, buffer_aliased=1
[FFX][Vulkan] info: 	Dimension[0]: 1
[FFX][Vulkan] info: 	Dimension[1]: 32
[FFX][Vulkan] info: 	Dimension[2]: 32
[FFX][Vulkan] info: 	Dimension[3]: 36
[FFX][Vulkan] info: Output tensor 1: set=0, binding=2, rank=4, buffer_aliased=0
[FFX][Vulkan] info: 	Dimension[0]: 1
[FFX][Vulkan] info: 	Dimension[1]: 128
[FFX][Vulkan] info: 	Dimension[2]: 128
[FFX][Vulkan] info: 	Dimension[3]: 4
[FFX][NSS] info: ctx_id=1 dispatch_id=0 event=context_create ... quality=Quality ... data_graph=128x128 ...
...
[  1/  1] PASS [3:8] nss_api.dispatch_triangle_upscale_changes_output_pixels (...)
Summary: pass=1, skipped=0, fail=0, expectedFail=0
```

> [!NOTE]
> During NFRU context creation via `ffx-api`, `FfxScopedLogSuppression`
> suppresses backend logs while still emitting
> `[FFX][NFRU] info: ctx_id=1 event=context_pipeline ... tensor=96x96 params_gate=48x48 ...`
> and verifying pipeline creation and output generation. To inspect NFRU
> graph tensor reflection and shapes directly, inspect `<stem>_graph_0.h`
> alongside `event=context_pipeline`; enable Vulkan validation layers when
> diagnosing Vulkan API or descriptor-binding mismatches.

To exercise all NSS and NFRU API/GPU checks, run the full component suites:

```bash
python3 unit_test/run_test_on_emulation_layer.py --suite nss_api --suite nfru_api
```

### Step 5: Run `vulkan_samples` or offline dataset replay

After unit tests pass, validate visual image quality in a full rendering or
dataset-replay workload (unit tests verify functional pixel changes, not visual
fidelity or quantization calibration):

1. Fetch sample dependencies and build with `--build-samples` (see
   [Sample Documentation](../samples/README.md#fetch-sample-dependencies)):

   ```bash
   bash samples/scripts/fetch_sample_dependencies.sh
   python3 build.py -t Release -b vk_linux_x64 --build-samples
   ```

2. Configure the emulation layer environment variables as documented in
   [User Guide — Environment variables](user_guide.md#environment-variables),
   then run an offscreen smoke check (or dataset replay with `NSS_DATASET_DIR` /
   `NFRU_DATASET_DIR` and `NSS_SAVE_EXR=1` / `NFRU_SAVE_EXR=1`):

   ```bash
   # Offscreen NSS realtime sample (Quality mode = 0)
   ./build_linux_x64/Release/samples/app/bin/Release/x86_64/vulkan_samples \
       sample nss --offscreen --hideui --stop-after-frame 30 \
       --app-arg NSS_QUALITY=0

   # Offscreen NFRU realtime sample (saves interpolated EXRs to result/nfru/)
   ./build_linux_x64/Release/samples/app/bin/Release/x86_64/vulkan_samples \
       sample nfru --offscreen --hideui --stop-after-frame 30 \
       --app-arg NFRU_SAVE_EXR=1
   ```

3. For reproducible A/B visual quality comparisons against a reference capture,
   run [`tools/dataset_replay`](../tools/dataset_replay/README.md) before and
   after replacing the `.vgf` and compare the output EXRs or generated videos.

---

## 5. Troubleshooting and Common Failure Modes

| Symptom / Log Output | Root Cause | Diagnostic Check | Resolution |
|---|---|---|---|
| `Model_Parser` aborts with `Could not open file ...` or `Invalid vgf header` | Missing Git LFS payload (pointer file instead of binary), empty file, or corrupted export | Check file size (`ls -lh .../data_graphs/**/*.vgf`); a ~130-byte text file is an unpulled LFS pointer | Run `git lfs pull`, or re-export the `.vgf` from Model Gym |
| `Model_Parser` aborts with `Incompatible vgf header` | VGF schema major/minor version mismatch between `ng-model-gym` (`ai-ml-sdk-model-converter`) and prebuilt `Model_Parser` (`libvgf`) | Run `sdk/tools/binary_store/Model_Parser -output=/tmp/ <file>.vgf` directly to isolate | Align Model Gym / converter version with the SDK, or rebuild `sdk/tools/ffx_model_parser` against the matching `libvgf` |
| New `.vgf` filename is ignored, compiler fails with missing `<stem>.h`, or `Model_Parser` re-runs on every build | `CMakeCompile*Shaders.txt` uses `file(GLOB ...)` without `CONFIGURE_DEPENDS`, `*_shaderblobs.cpp` still includes the old header, or the filename contains `-` (`CMakeCompileShaders.txt` tracks `NAME_WLE` while `Model_Parser` writes `_`) | Search build output for `Model_Parser` invocations and check `<build_dir>/ffx_graphs/` | Name custom `.vgf` files with underscores (`_`), update `ffx_nss_shaderblobs.cpp` / `ffx_frameinterpolation_shaderblobs.cpp`, and run `build.py --clean` |
| Overwritten `.vgf` does not trigger header regeneration | New `.vgf` has an older `mtime` than the existing header in `<build_dir>/ffx_graphs/` | Check timestamps on `.vgf` vs `<build_dir>/ffx_graphs/<stem>.h` | `touch` the `.vgf` file or rebuild with `build.py --clean` |
| Build succeeds, or `CreateDataGraphPipelineVK` misses expected tensors / multi-graph error | VGF contains multiple graph modules or compute modules (`parseVgf()` emits a `<stem>_graph_<idx>.h` per graph module, but `writeHeaderFile()` hardcodes `g_<stem>_Info` to `graph_0` only, while compute modules are discarded) | Inspect `<stem>_graph_0.h` and disassemble `<stem>_graph_0.spv` using `spirv-dis` | Re-export from Model Gym so the entire neural network lowers to a single graph partition |
| `data graph shape inference failed` (`FFX_ERROR_BACKEND_API_ERROR`) | Input tensor rank/layout is not 4D NHWC with dynamic `(H, W)`, or graph uses ops unsupported by bundled `SPIRV-Tools` | Check `inputTensorDims` in `<stem>_graph_0.h` and inspect `<stem>_graph_0.spv` | Re-export with `output.export.dynamic_shape = true` and compatible TOSA/ExecuTorch versions |
| `vkCreateDataGraphPipelinesARM failed` or binding errors | Tensor descriptor set is not `0`, bindings do not match `0`/`1`/`2`, or tensor format is not `VK_FORMAT_R8_SINT` (`14`) | Check `inputTensorSets`, `inputTensorBindings`, `inputTensorFormats` in `<stem>_graph_0.h` | Ensure VGF I/O slots use set `0`, bindings `0`/`1`/`2` (`Resource_0_input`, `Resource_1_output`, `Resource_2_output`), and `R8_SINT` |
| Output tensor channel count differs from SDK expectation (e.g. `Dimension[3]: 16` instead of `36` in NSS Quality) | Wrong quality model placed (e.g. `mid_low` in `high` slot) or architecture changed without updating `kKpnChannels` / component tensor setup | Run with `FFX_SDK_LOG_LEVEL=info` and compare `Output tensor 0/1` `Dimension[3]` against [Section 3.3](#33-runtime-reflection-shape-inference-and-tensor-contracts); enable Vulkan validation layers | Match the VGF to the slot's expected channel count (or update `kKpnChannels` / component `KpnTensorChannel` together). Note that oversized buffer-aliased tensors can appear to pass basic dispatch tests while silently reading uninitialized channels |
| Pipeline runs cleanly, but output has color tint, blown highlights, crushed blacks, or ghosting | Hardcoded `scale`/`zero_point` in SDK shaders or host constants does not match the newly exported model | Compare `*-metadata.json` (`SINT` and `SNORM` entries) against `ffx_nss_preprocess.h`, `ffx_nss_postprocess.h`, or `ffx_frameinterpolation.cpp` | Update the constants listed in [Section 3.4](#34-quantization-metadata-coupling) and rebuild |
| `sdk_unit_test` reports `SKIP` or sample fails device selection | Missing or misordered Arm ML Emulation Layer (`VK_LAYER_ML_Graph_Emulation` must precede `VK_LAYER_ML_Tensor_Emulation`) | Run `python3 unit_test/run_test_on_emulation_layer.py --list-device` and check `VK_INSTANCE_LAYERS` / `VK_ADD_LAYER_PATH` | Download and configure the compatible emulation layer (`v0.11.0`) per [User Guide](user_guide.md#ml-emulation-layer-for-vulkan) |
