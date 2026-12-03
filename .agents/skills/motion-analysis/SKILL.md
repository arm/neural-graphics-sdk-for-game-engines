---
name: motion-analysis
description: "Analyze NSS and NFRU motion vectors for MotionVectorScale sign/units, MotionVectorsJitterCancellation, full-frame constant encoding bias, and effective numerical precision / staircase quantization (banding risk). Use when debugging ghosting, trailing, motion smearing, blocky motion artifacts, banding on smooth velocity gradients, or MV scale/sign/precision issues."
compatibility: "Requires Python 3.11+, numpy, and OpenEXR."
---

<!-- SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com> -->
<!-- SPDX-License-Identifier: MIT -->

# Motion vector analysis

Locate the SDK root three directories above this skill and run from there. Follow
the [dataset validator guide](../../../tools/dataset_validator/README.md),
[NSS motion-vector guide](../../../docs/NSS/NSS.md#providing-motion-vectors), and
[NFRU prepare-dispatch guide](../../../docs/NFRU/NFRU.md#prepare-dispatch) for
coordinate and scale conventions. Install dependencies if missing via
`python -m pip install -r tools/dataset_validator/requirements.txt`.

## Scope

This skill analyzes motion-vector semantics and numerical precision for both
**NSS** (consecutive frames) and **NFRU** (even source frames `motion_m2` /
`motion_t-2`):

1. **`MotionVectorScale` direction and units**: evaluates backward-warp edge
   residuals across `[±1, ±1]` sign multipliers and UV vs. pixel unit hypotheses.
2. **`MotionVectorsJitterCancellation`**: compares raw vs. jitter-cancelled MV
   hypotheses and flags `motion.jitter_cancellation.mismatch` when contradicting
   `<sequence>.json`.
3. **Constant spatial bias (`motion.constant_bias.suspect`)**: detects un-decoded
   unsigned `+0.5` velocity biases or fixed viewport offsets where every frame
   has a non-zero spatial median shift (`>= 0.15 px`) and all sign candidates
   worsen static-edge alignment compared to zero motion (`mean_error_ratio > 1.25`).
4. **Effective numerical precision / quantization (`motion.precision.*`)**:
   measures smooth-gradient step quanta and staircase plateau ratios
   (`>= 0.15 px` warning, `>= 0.50 px` error risking severe banding/block
   artifacts).

## Run the supported command

```bash
# Auto-selects x2 if declared, or the dataset's first declared ratio when --scale is omitted
python tools/dataset_validator/validate_dataset.py motion "<DATASET_1>" ["<DATASET_2>" ...] \
  --profile auto
```

Workspace rules:
- Omitting `--output-dir` writes to
  `<SDK_ROOT>/agents_output/dataset-validation-<YYYYMMDD-HHMMSS>/<dataset_slug>/motion-analysis/`
  and refreshes `<dataset_slug>/index.html` and `<BATCH_ROOT>/index.html`.
- Pass multiple datasets in one command, or pass
  `--batch-root "<EXISTING_SESSION_BATCH_ROOT>"` whenever a
  `dataset-validation-<YYYYMMDD-HHMMSS>` workspace already exists in the session.

## Outputs, interpretation, and gotchas

Inspect `motion-analysis.md` and `motion-analysis.json`:

- Report per-axis `confirmed`, `partially_confirmed`, or `inconclusive`
  `MotionVectorScale` multipliers, `MotionVectorsJitterCancellation` state, and
  `motion_precision` (`status`, `quantum_render_pixels`, `plateau_ratio`,
  `estimated_effective_bits`).
- **Gotcha — `MotionVectorScale` is a multiplier**: in replay `config.json`,
  `MotionVectorScale` multiplies the per-frame/default scale
  (`[-renderWidth, -renderHeight]`); `[1.0, 1.0]` preserves the documented scale
  rather than setting `1 px` motion.
- **Gotcha — `HALF`/`FLOAT` EXR headers hide 8-bit velocity quantization**:
  engines rendering velocity to 8-bit `UNORM`/`SNORM` before exporting to EXR
  pass structural spec checks yet cause staircase banding; recommend upgrading
  the engine velocity target to `R16G16_SFLOAT` or `R32G32_SFLOAT`.
