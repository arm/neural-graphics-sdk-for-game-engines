<!--
/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */
-->

# Dataset Replay

`tools/dataset_replay/replay_dataset.py` runs single or batch parameter-variant
dataset replays on the **NSS** and **NFRU** Vulkan samples without copying or
modifying the source dataset.

## Agent workflow

The [dataset-replay skill](../../.agents/skills/dataset-replay/SKILL.md) uses
this tool to run single or batch parameter configurations (`JitterScale`,
`MotionVectorScale`, `FlipDepth`, `MotionVectorsJitterCancellation`,
`TransposeViewProjectionOnLoad`, `Exposure`, `Tonemap`) via `vulkan_samples --offscreen`,
verify runtime logs and saved EXR frames, and emit `results/replay-manifest.json`
plus `replay-summary.md`. For full
multi-stage integration debugging with offline diagnostics, video encoding, and
`<workspace>/index.html`, see
[tools/integration_debug/README.md](../integration_debug/README.md).

## Prerequisites

The NFRU fallback exposure is the documented `e^2` default. Replay and video
keep that trivial value local so importing the stdlib-only replay package does
not load the video's NumPy/OpenEXR dependencies or require an extra shared
runtime package. Their regression suites check the same documented value.

Build `vulkan_samples` with `--offscreen` support before running replay.
On Linux x64, the default Direct-to-Display (D2D) build is sufficient; no X11
WSI override is required:

```bash
python build.py -t Release -b vk_linux_x64 --build-samples
```

The runner always launches NSS and NFRU with `--offscreen`, rendering without
a display, Vulkan surface or swapchain. It does not use `--headless-surface`
or require `VK_EXT_headless_surface`, X11 or an active `DISPLAY`. A compatible
Vulkan device and any required ML emulation layers are still necessary.

For devices requiring Vulkan ML emulation, use this SDK's downloader from the
SDK root, not an emulation-layer copy vendored by another project:

```bash
python scripts/download_emulation_layer.py
```

The script selects the version in the SDK [compatibility matrix](../../docs/compatibility_matrix.md)
and installs the host package under `deps/emulation_layer/<platform>/`. The
runner discovers that package automatically. The downloader replaces an
existing host package, so inspect it before rerunning and obtain permission
before replacing a user-managed installation. Use `--vk-emul-layer-path` only
for an explicitly requested, version-verified alternative.

## Usage

Use a new `--output-dir` for each replay, including dry runs. An existing
`results/` directory is rejected before any variant runs; previous configs,
logs, and EXRs are never reused or deleted. Pre-validation reports may already
exist in the output directory.

Dataset and output paths cannot contain commas or semicolons because the
sample's `--app-arg` parser reserves these separators. The runner rejects them
before execution instead of passing truncated paths to the sample. Process
launch errors are recorded as failed variants in the replay manifest.

For NFRU, the expected saved-frame count excludes the first source frame and
every consumed even source frame marked `Reset`. These frames initialize history
and do not produce saved interpolation outputs.

### Configuration precedence and variant selection

- `--sample` defaults to `auto`, which infers `nfru` when NFRU motion/optical-flow/output directories (`{scale}/motion_m2`, `{scale}/motion_t-2`, `optical_flow_p2`, or `result/nfru_{scale}`) are present and `nss` otherwise. Explicit `--sample nss` or `--sample nfru` overrides auto-detection.
- `--scale` selects an input ratio in `[1.0, 3.0]`, for example `x1`, `x1_5`, or `1.5`. When omitted, replay selects `x2` if available, or the dataset's first declared ratio otherwise.
- Parameter precedence is:
  `--batch-config` > `--variant-plan` (`variant-plan.json`) > `<dataset>/config.json` > `<sequence>.json` > `sample_default`.
- With `--variant-plan` (or `--from-validation-report`), parameters planned by
  the variant plan for the selected sequence take precedence: confirmed
  dimensions and confirmed vector axes stay fixed, while unresolved candidates
  expand as a sweep (never locked out by `<dataset>/config.json`).
- For parameters not planned by `variant-plan.json` (most notably `Exposure`,
  and any key omitted or left unresolved as `null`), or when running standalone
  without `--variant-plan`, `<dataset>/config.json` is validated and merged
  over `<sequence>.json` and `sample_default` (matching `vulkan_samples` and
  `exposure-analysis`).
- Without `--variant-plan`, `--batch-config`, or `<dataset>/config.json`, replay
  runs once using `<sequence>.json` declarations and documented defaults
  (`JitterScale=[1,1]`, `MotionVectorScale=[1,1]`, `FlipDepth=false`).
- Single-variant parameter overrides are configured through `<dataset>/config.json`;
  multi-variant sweeps or explicit overrides are supplied via `--batch-config`
  JSON entries (`jitter_scale`, `motion_vector_scale`, `reverse_z` / `ReverseZ`,
  `flip_depth`, `motion_vectors_jitter_cancellation`,
  `transpose_view_projection`, `exposure`, `tonemap`).
- `ReverseZ` overrides the effective SDK depth-convention state
  (`depthInverted`) without modifying source metadata; `FlipDepth` controls the
  depth-pixel transform action (uploading `1.0 - depth` when `true`). When
  `ReverseZ` is explicitly set, it is independent of `FlipDepth`; when
  omitted, `depthInverted` preserves legacy `sequence.ReverseZ XOR FlipDepth`.
- `--frames N` is an explicit source-step limit for a smoke test. Omit it for
  all frames. NFRU consumes even source frames, so 60 metadata frames yield
  30 source steps and normally 29 saved interpolations. NSS saves one output
  per source step. Increase `--timeout` for long captures if necessary.
- When `<sequence>.json` contains non-positive `Exposure <= 0` and no explicit
  `Exposure` is provided via `--batch-config` or `<dataset>/config.json`, NFRU
  variants default to `Exposure = e^2` (`~7.389056`) for Reinhard tonemapping
  on load, while NSS variants default to `Exposure = 1.0`.
- Batch configuration files list exact variants and inherit unset axes from
  `--variant-plan`, then `<dataset>/config.json`, then defaults.

Validation reports must match the source dataset, sample/profile, scale and
sequence and describe a complete scan. Malformed, unrelated or missing
recommendations fail instead of reverting silently to a sweep. Factual
dataset/convention `FAIL` reports (`replayable: true`, including render-scale
mismatch and trailing frame truncation (uniform or uneven across required lanes)
with a contiguous aligned prefix of at least two replay steps) continue
automatically with the resolved/sweep variants (bounded to the contiguous aligned prefix determined by
`Dataset Spec Check` when trailing frames are missing); unreplayable
specification failures (`replayable: false` from `Dataset Spec Check`) stop
before replay and print blocking `check_id`s and remediation steps. Baked-in
matrix jitter and declaration errors should be corrected at capture, not hidden
by replay variants.

### Single variant replay

```bash
python tools/dataset_replay/replay_dataset.py DATASET_PATH \
  --sample nss \
  --sequence 0000 \
  --scale x2 \
  --output-dir agents_output/replay-run
```

### Explicit batch configuration file

```bash
python tools/dataset_replay/replay_dataset.py DATASET_PATH \
  --sample nfru \
  --sequence 0000 \
  --batch-config variants.json \
  --output-dir agents_output/nfru-replay
```

### Targeted replay from a variant plan

To replay unresolved candidates produced by `validate_dataset.py plan-variants`:

```bash
python tools/dataset_replay/replay_dataset.py DATASET_PATH \
  --sample nss \
  --variant-plan agents_output/capture/reports/variant-plan.json \
  --output-dir agents_output/replay-exposure
```

Default output is `agents_output/dataset-replay-<timestamp>`; use a fresh
`--output-dir` if `results/` already exists.

## Outputs

Generated variant configs are complete external configs under
`results/<variant_id>/config.json`. When `<dataset>/config.json` exists, it is
merged into generated variant configs for parameters not planned by
`--variant-plan` (such as `Exposure`, or all keys when `--variant-plan` is
omitted) without modifying the read-only source file, and its path is recorded
as `dataset_config` in `replay-manifest.json`.
Variant parameters record `exposure_override` so video generation can
distinguish a constant configured exposure from per-frame sequence values.

Runtime verification requires the logged effective `depthInverted` and
`motionVectorsJitterCancellation` flags to match every variant, including
baseline values and missing legacy declarations (sample default `false`).
Expected EXR counts alone do not establish that the correct flags were used.

Under `--output-dir`:

- `replay-summary.md`: Human-readable Markdown summary of variants, effective
  parameters, saved frame counts, and failure reasons.
- `results/<variant_id>/config.json`: Per-variant configuration passed via
  `NSS_CONFIG_PATH` or `NFRU_CONFIG_PATH`.
- `results/<variant_id>/replay.log`: Runtime log captured via `--log-file`.
  Requested cancellation and flipped-depth context flags must be confirmed by
  the log; a stale binary or conflicting explicit flags fail verification.
- `results/<variant_id>/output/<sample>_<ratio>/<sequence>/####.exr`: Saved
  replay EXR frames, for example `nss_x2`, `nfru_x1`, or `nfru_x2`.
- `results/replay-manifest.json`: Machine-readable summary of all variants, effective
  parameters, log/output paths, and `PASS`/`FAIL` status. `requested_frames`
  records the effective source-step count; `frame_limit` is `null` for all
  frames. `dataset_reverse_z` records the source declaration, while each
  variant's `reverse_z` records the effective SDK depth-inverted state (after
  any `ReverseZ` override) independently of `flip_depth`.
  Artifact paths are relative to the manifest's `results/` directory.

For end-to-end orchestration and interactive `<workspace>/index.html` report
generation, see [tools/integration_debug/README.md](../integration_debug/README.md).
