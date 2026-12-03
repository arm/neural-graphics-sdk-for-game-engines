---
name: jitter-analysis
description: "Analyze NSS camera jitter sequence quality, sliding temporal-window quadrant coverage, pixel-domain jitter authenticity, JitterScale sign/magnitude, and post-unjitter static-edge residual shake with scatter plots and unjitter comparison videos. Use when debugging NSS frame shaking, sub-pixel shimmer or flicker on static edges, soft or blurry temporal convergence, or verifying camera jitter."
compatibility: "Requires Python 3.11+, numpy, and OpenEXR; ffmpeg on PATH is required unless --no-visuals is passed."
---

<!-- SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com> -->
<!-- SPDX-License-Identifier: MIT -->

# NSS jitter analysis

Locate the SDK root three directories above this skill and run from there. Follow
the [dataset validator guide](../../../tools/dataset_validator/README.md) and
[NSS jitter documentation](../../../docs/NSS/NSS.md#providing-jitteroffset) for
jitter conventions, thresholds, and interpretation limits. Install dependencies
if missing via `python -m pip install -r tools/dataset_validator/requirements.txt`
(and ensure `ffmpeg` is on `PATH`, or pass `--no-visuals` when MP4 encoding is
unavailable).

## Scope

This skill diagnoses **NSS** camera jitter across four layers:

1. **Sample pattern & sliding temporal window**: `[-0.5, 0.5]` render-pixel
   bounds/span, phase length (`>= 32` recommended), quadrant balance, and local
   sliding-window coverage (`min_window_quadrants`, `max_window_centroid_pixels`).
2. **Jitter authenticity (`--jitter-mode`)**: verifies that declared jitter
   offsets in `<sequence>.json` match actual sub-pixel shifts in rendered frames.
3. **`JitterScale` fitting**: fits per-axis sign and amplitude (`[±1, ±1]`, `0.5x`,
   `2x`) against static high-gradient edges or ground truth.
4. **Post-unjitter static-edge residual stability**: verifies that unjittering
   input color actually stabilizes static geometry; flags
   `jitter.unjitter_residual_shake` when a valid Halton sequence still leaves
   static edges oscillating.

## Run the supported command

```bash
# Auto-selects x2 if declared, or the dataset's first declared ratio when --scale is omitted
python tools/dataset_validator/validate_dataset.py jitter "<DATASET_1>" ["<DATASET_2>" ...] \
  --profile auto \
  --jitter-mode auto
```

Pass `--sequence <ID>` or `--diagnostic-frames <RANGE>` when narrowing scope, or
`--no-visuals` when MP4/SVG artifacts are not needed.

Workspace rules:
- Omitting `--output-dir` writes to
  `<SDK_ROOT>/agents_output/dataset-validation-<YYYYMMDD-HHMMSS>/<dataset_slug>/jitter-analysis/`
  and refreshes `<dataset_slug>/index.html` and `<BATCH_ROOT>/index.html`.
- Pass multiple datasets in one command, or pass
  `--batch-root "<EXISTING_SESSION_BATCH_ROOT>"` whenever a
  `dataset-validation-<YYYYMMDD-HHMMSS>` workspace already exists in the session.

## Outputs, interpretation, and gotchas

Inspect the generated files without modifying the source dataset:

- `jitter-analysis.md` & `jitter-analysis.json`: human-readable summary,
  structured findings, `jitter_verification.unjitter_stability`, and recommended
  `JitterScale` candidates.
- `artifacts/jitter/scatter_<seq>.svg` & `artifacts/jitter_videos/<seq>/jitter/*.mp4`:
  2D phase scatter plot over `[-0.5, 0.5]` and synchronized `raw_jittered.mp4`,
  `unjittered_documented.mp4`, and candidate `unjittered_jit_*.mp4` clips.
- **Gotcha — valid Halton math does not guarantee stable unjittering**: if
  `jitter.unjitter_residual_shake` fires despite a mathematically valid sequence,
  suspect a 1-frame GPU/metadata lag or wrong projection matrix injection point.
- **Gotcha — NFRU**: NFRU consumes already-unjittered `presentColor`
  (`NOT_APPLICABLE`); use [motion-analysis](../motion-analysis/SKILL.md) for NFRU
  MV jitter cancellation and [depth-analysis](../depth-analysis/SKILL.md) for
  baked-in `ViewProjection` jitter.
