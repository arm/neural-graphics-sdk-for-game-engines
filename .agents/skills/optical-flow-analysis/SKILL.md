---
name: optical-flow-analysis
description: "Analyze NFRU optical_flow_p2 captures for cadence, units, and frame pairing by comparing TP1/TM1 vs. older TP1/TM3 RGB warp PSNR. Use when debugging NFRU frame-interpolation lag, ghosting on fast motion, stale colour history, barrier synchronization leads, or optical-flow frame misalignment, even when optical_flow_p2 is not explicitly named."
compatibility: "Requires Python 3.11+, numpy, and OpenEXR."
---

<!-- SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com> -->
<!-- SPDX-License-Identifier: MIT -->

# NFRU optical-flow analysis

Locate the SDK root three directories above this skill and run from there. Follow
the [dataset validator guide - Optical-flow pairing warning](../../../tools/dataset_validator/README.md#optical-flow-pairing-warning)
and [NFRU internal resolution capping](../../../docs/NFRU/NFRU.md#internal-resolution-capping)
for exact frame indexing and pixel-unit scaling rules. Install dependencies if
missing via `python -m pip install -r tools/dataset_validator/requirements.txt`.

## Scope

This skill applies to **NFRU** captures containing `optical_flow_p2`:

- Validates OF EXR structure, dimensions, channels (`R, G`), and finite values
  across both SDK midpoint layouts (`optical_flow_p2/<seq>/####.exr`, odd index
  `m` pairing `m+1 / m-1` vs. older `m+1 / m-3`, forward `of_input_pixels`) and
  method layouts (`optical_flow_p2/<method>/<seq>/####.exr`, even index `s`
  pairing `s+2 / s` vs. older `s+2 / s-2`, backward `uv`).
- Emits warning `optical_flow.older_pair_better` whenever linear RGB warp
  `PSNR(TP1/TM3) > PSNR(TP1/TM1)`.
- Returns `NOT_APPLICABLE` if run on an NSS dataset or an NFRU capture without
  `optical_flow_p2`.

## Run the supported command

```bash
# Auto-selects x2 if declared, or the dataset's first declared ratio when --scale is omitted
python tools/dataset_validator/validate_dataset.py optical-flow "<DATASET_1>" ["<DATASET_2>" ...] \
  --profile auto
```

Workspace rules:
- Omitting `--output-dir` writes to
  `<SDK_ROOT>/agents_output/dataset-validation-<YYYYMMDD-HHMMSS>/<dataset_slug>/optical-flow-analysis/`
  and refreshes `<dataset_slug>/index.html` and `<BATCH_ROOT>/index.html`.
- Pass multiple datasets in one command, or pass
  `--batch-root "<EXISTING_SESSION_BATCH_ROOT>"` whenever a
  `dataset-validation-<YYYYMMDD-HHMMSS>` workspace already exists in the session.

## Outputs, interpretation, and gotchas

Inspect `optical-flow-analysis.md` and `optical-flow-analysis.json`:

- Report total vs. compared OF frames (so reset-boundary or missing-TM3 skips
  are not mistaken for compared passes) and list only the frame numbers that
  triggered `optical_flow.older_pair_better` warnings; leave full per-frame
  MSE/PSNR arrays in JSON.
- **Gotcha — warning is a lead, not a root-cause verdict**: preserve **warning**
  severity—`PSNR(TP1/TM3) > PSNR(TP1/TM1)` prompts checking colour history and
  barrier synchronization, and is not standalone proof of an SDK or capture bug.
