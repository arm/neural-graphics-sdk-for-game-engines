---
name: depth-analysis
description: "Analyze NSS and NFRU depth buffers and ViewProjection matrices: report declared ReverseZ alongside sampled Depth EXR preview images for visual near/far verification, check matrix layout/transpose and baked-in jitter, and verify depth-motion-projection parallax agreement. Use when debugging disocclusion ghosting or halos, inverted near/far depth, ReverseZ or FlipDepth mismatches, or NFRU dynamic-mask issues."
compatibility: "Requires Python 3.11+, numpy, and OpenEXR."
---

<!-- SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com> -->
<!-- SPDX-License-Identifier: MIT -->

# Depth and ViewProjection analysis

Locate the SDK root three directories above this skill and run from there. Follow
the [dataset validator guide](../../../tools/dataset_validator/README.md),
[NSS depth guide](../../../docs/NSS/NSS.md#providing-depth-buffer), and
[NFRU troubleshooting guide](../../../docs/NFRU/NFRU.md#depth-convention-and-disocclusion)
for depth and camera-matrix contracts. Install dependencies if missing via
`python -m pip install -r tools/dataset_validator/requirements.txt`.

## Scope

1. **Declared `ReverseZ` & visual EXR previews**: reports the dataset's declared
   `ReverseZ` boolean alongside rendered side-by-side preview PNGs (`Raw [0..1]`
   and `[P1..P99]` contrast-stretched) so a human or vision-capable agent can
   immediately verify foreground vs. sky brightness:
   - `ReverseZ = true`: near foreground geometry must look **bright** (closer to
     `1.0`) and far sky/background **dark** (closer to `0.0`).
   - `ReverseZ = false`: near foreground geometry must look **dark** and far
     sky/background **bright**.
2. **`ViewProjection` layout & unjittered check**: tests row-major vs.
   column-major matrix layouts against `CameraNearPlane` / `NearPlane`
   (determining `viewproj_reverse_z` and NFRU `TransposeViewProjectionOnLoad`)
   and detects illegal baked-in projection jitter (`metadata.viewproj.jittered`).
3. **Geometric parallax verification**: on translating-camera pairs with
   resolved motion, compares `depth` vs. `1 - depth` reprojection inliers to
   classify `match`, `viewproj_mismatch_flip_resolvable` (resolvable via replay
   `FlipDepth=true`), `declaration_mismatch`, or `inconclusive`.

## Run the supported command

```bash
# Auto-selects x2 if declared, or the dataset's first declared ratio when --scale is omitted
python tools/dataset_validator/validate_dataset.py depth "<DATASET_1>" ["<DATASET_2>" ...] \
  --profile auto
```

Workspace rules:
- Omitting `--output-dir` writes to
  `<SDK_ROOT>/agents_output/dataset-validation-<YYYYMMDD-HHMMSS>/<dataset_slug>/depth-analysis/`
  and refreshes `<dataset_slug>/index.html` and `<BATCH_ROOT>/index.html`.
- Pass multiple datasets in one command, or pass
  `--batch-root "<EXISTING_SESSION_BATCH_ROOT>"` whenever a
  `dataset-validation-<YYYYMMDD-HHMMSS>` workspace already exists in the session.

## Outputs, interpretation, and gotchas

Inspect `depth-analysis.md`, `depth-analysis.json`, and
`artifacts/depth/<seq>/frame_####.png`:

- Report `declared_reverse_z`, `viewproj_reverse_z`, `observed_depth_reverse_z`,
  unjittered `ViewProjection` status, and recommended `FlipDepth` /
  `TransposeViewProjectionOnLoad` candidates.
- **Gotcha — never infer `ReverseZ` from depth histograms alone**: sky-heavy vs.
  indoor scenes invert raw depth quantiles; always verify or link
  `artifacts/depth/<seq>/frame_####.png` when geometric parallax is
  `inconclusive`.
