---
name: dataset-replay
description: "Build vulkan_samples, verify the Vulkan/emulation environment, and run standalone offscreen NSS or NFRU dataset replay with documented defaults, explicit config overrides, or an existing variant plan without modifying source datasets. Use ONLY when replaying captured datasets to EXR frames without dataset validation/testing; when the user asks to validate, test, check, or debug datasets (including validate + replay + video), use dataset-integration-debug instead."
compatibility: "Requires Python 3.11+, built vulkan_samples (--offscreen), and Vulkan 1.4 with native Arm ML extensions or Arm ML Emulation Layer; post-replay EXR validation requires numpy and OpenEXR."
---

<!-- SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com> -->
<!-- SPDX-License-Identifier: MIT -->

# Dataset replay

Locate the SDK root three directories above this skill and run from there. Use
the [dataset replay tool guide](../../../tools/dataset_replay/README.md) and
[sample guide](../../../samples/README.md) for supported CLI flags and
`config.json` overrides (`Exposure`, `ReverseZ`, `FlipDepth`, `JitterScale`,
`MotionVectorScale`, `MotionVectorsJitterCancellation`,
`TransposeViewProjectionOnLoad`, `Tonemap`). For NFRU, the model expects
Reinhard-tonemapped input (`Exposure=e^2` when sequence `Exposure <= 0`) for
linear HDR captures (`Tonemap=true`), whereas captures whose `ground_truth`
EXRs are already LDR `[0, 1]` MUST skip loader tonemapping (`Tonemap=false`) to
avoid double-tonemapping.

This skill runs **standalone dataset replay only** (outputting EXRs,
`replay-manifest.json`, and `replay-summary.md`). Whenever the user asks to
**validate, test, verify, check, or debug** dataset(s)—including combined
requests such as *"validate these datasets and also replay / generate videos"*—use
[dataset-integration-debug](../dataset-integration-debug/SKILL.md)
(`run_integration_debug.py`) so Stage 1 (`spec-check`) and Stage 2
(`Integration Validation` + `variant-plan`) run before replay.

## 1. Safety and workspace rules

- Source datasets are strictly read-only: never copy, edit, or write files inside
  the dataset directory, and never evaluate untrusted strings from metadata.
- Always invoke `tools/dataset_replay/replay_dataset.py` rather than crafting
  `config.json` manually; it isolates per-variant configs and EXRs under
  `<OUTPUT_DIR>/results/<variant_id>/`.
- When `--scale` is omitted, replay selects `x2` if declared in
  `<sequence>.json`, or the dataset's first declared input ratio (such as `x1` or
  `x1_5`) otherwise; pass `--scale <ratio>` only when targeting a specific ratio.
- Default workspace (when `--output-dir` is omitted):
  `<SDK_ROOT>/agents_output/dataset-replay-<YYYYMMDD-HHMMSS>/<dataset_slug>/dataset-replay/`
  (plus `<dataset_slug>/index.html` and top-level `index.html`).
- For multi-dataset requests or when an
  `agents_output/dataset-validation-<YYYYMMDD-HHMMSS>/` `<BATCH_ROOT>` already
  exists in the current session, reuse that single `<BATCH_ROOT>` via
  `--batch-root "<EXISTING_BATCH_ROOT>"` (or run
  `run_integration_debug.py "<DATASET_PATH>" --replay --output-dir "<EXISTING_BATCH_ROOT>"`
  when replaying variants on an already-validated dataset).

## 2. Build `vulkan_samples` and verify Vulkan / emulation layers

1. Before building `vulkan_samples`, verify sample dependencies (`samples/third_party/*`)
   and runtime assets (`samples/assets/fonts/Roboto-Regular.ttf`) are present.
   If missing, fetch them using the repository script (obtain permission before
   network fetches):
   ```bash
   # Linux
   bash samples/scripts/fetch_sample_dependencies.sh

   # Windows
   powershell -ExecutionPolicy Bypass -File samples/scripts/fetch_sample_dependencies.ps1
   ```
2. Ensure `vulkan_samples` is built with `--offscreen` support (no X11/Wayland
   `DISPLAY` is needed):
   ```bash
   # Linux x64
   python build.py -t Release -b vk_linux_x64 --build-samples

   # Windows x64
   python build.py -t Release -b vk_windows_x64 --build-samples
   ```
3. On hosts requiring Vulkan ML emulation, confirm
   `deps/emulation_layer/<platform>/` exists or install the SDK-validated
   package via `python scripts/download_emulation_layer.py` (ask before
   replacing an existing user-managed copy).
4. Verify device and layer readiness before multi-variant runs using
   `vulkaninfo --summary` with the intended layer paths (`VK_ADD_LAYER_PATH` and
   `LD_LIBRARY_PATH` / `PATH`), confirming `VK_LAYER_ML_Graph_Emulation` and
   `VK_LAYER_ML_Tensor_Emulation` are enumerated when needed.

## 3. Execute dataset replay

Run `replay_dataset.py` from the SDK root with literal quoted paths (omit
`--frames` to replay all source steps unless a bounded smoke run was requested):

```bash
# Single explicit configuration replay (auto-selects x2 or first declared ratio when --scale is omitted)
python tools/dataset_replay/replay_dataset.py "<DATASET_PATH>" \
  --sample auto \
  --sequence 0000 \
  --jitter-scale 1,1

# Replay unresolved candidates from a variant-plan.json
python tools/dataset_replay/replay_dataset.py "<DATASET_PATH>" \
  --variant-plan "<VARIANT_PLAN_JSON>" \
  --output-dir "<OUTPUT_DIR>"
```

## 4. Verify outputs (validation loop)

1. Confirm exit code and inspect `replay-summary.md` and
   `results/replay-manifest.json` (`replay.log` context flags `depthInverted` &
   `motionVectorsJitterCancellation`, context creation, and saved frame counts).
2. Run post-replay EXR validation (install
   `python -m pip install -r tools/dataset_validator/requirements.txt` if
   `OpenEXR`/`numpy` is missing) so corrupt or `NaN`/`Inf` EXRs are caught before
   video encoding or analysis:
   ```bash
   python tools/dataset_validator/validate_dataset.py spec-check \
     --replay-manifest "<WORKSPACE>/results/replay-manifest.json"
   ```

## Gotchas

- **Default single-variant behavior**: without `--variant-plan` or sweep flags,
  `replay_dataset.py` runs one replay with documented metadata values
  (`[1.0, 1.0]`, `FlipDepth=false`). Pass `--jitter-scale`, `--mv-scale`, or
  `--flip-depth` with **no arguments** to sweep candidate signs explicitly.
- **`ReverseZ` vs. `FlipDepth`**: `ReverseZ` (SDK `depthInverted` state) and
  `FlipDepth` (`1.0 - depth` depth-pixel upload transform) can be overridden
  independently (`--reverse-z` and `--flip-depth`). When `--reverse-z` /
  `ReverseZ` is explicitly set, `FlipDepth` does not modify `depthInverted`;
  when `ReverseZ` is omitted, legacy `FlipDepth=true` preserves
  `sequence.ReverseZ XOR FlipDepth`.
- **`MotionVectorScale` is a multiplier**: replay config `MotionVectorScale`
  multiplies the per-frame/default scale (`[-renderWidth, -renderHeight]`), not
  raw pixel units.
