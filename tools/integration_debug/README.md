<!--
/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */
-->

# Integration Debug & HTML Report Generator

`tools/integration_debug/` orchestrates end-to-end **NSS** and **NFRU** dataset
integration debugging and builds the self-contained interactive `<workspace>/index.html`
dashboard.

## Four-stage pipeline & agent workflows

Each workspace tracks four Title-Case pipeline stages (`PASS` / `FAIL` /
`NOT_RUN` / `DRY_RUN` — there is no `FATAL` status):

1. **Dataset Spec Check**: structural specification and metadata check
   (`reports/spec-check.{json,md}`). Computes each sequence's common contiguous
   `replayable_range`; trailing truncation (uniform or uneven across required
   lanes) with a gap-free prefix of at least 2 overlapping aligned source steps
   from frame `0` remains `replayable: true` (replaying that prefix), while
   blocking errors set `replayable: false` and stop before `Dataset Replay`.
2. **NSS Integration Validation** / **NFRU Integration Validation**: semantic
   resource convention and precision checks (`motion-analysis`, `depth-analysis`,
   plus `jitter-analysis` & `exposure-analysis` for NSS or
   `optical-flow-analysis` for NFRU), NFRU LDR vs linear HDR `Tonemap`
   detection, and candidate variant planning (`reports/variant-plan.{json,md}`).
   `FAIL` indicates semantic resource issues while remaining replayable
   (`replayable: true`).
3. **Dataset Replay** *(explicit `--replay` in CLI; default in the `Dataset
   Validation` agent after Stage A pruning)*: runs candidate variants via
   `vulkan_samples --offscreen` (`results/replay-manifest.json`, automatically
   applying Stage A `reports/visual-qa.json` `locked_overrides` when re-run in
   place) and verifies saved output EXRs (`reports/post-validation.{json,md}`).
4. **Video Generation** *(with `--replay`)*: encodes per-variant MP4 videos
   plus matched-color-space `reference_videos` (`Ground Truth (GT)` and
   `Dataset Result` when present) in `videos/video-manifest.json`.

The interactive `index.html` report is generated or refreshed in both offline
and replay runs; report generation is not a fifth pipeline stage.

- [dataset-integration-debug](../../.agents/skills/dataset-integration-debug/SKILL.md)

Because unresolved conventions can expand to multiple replay variants, GPU
replay and replay video encoding are **opt-in (`--replay`)**. Developers can
inspect the fast offline diagnostics and `reports/variant-plan.md` first, then
re-run with `--replay --output-dir <EXISTING_WORKSPACE>` to execute variant
replay in place and upgrade `index.html`. When `--replay` is used,
`comparison.mp4` is omitted because `index.html` provides interactive
split-screen wipe, side-by-side, zoom, and raw Float32 EXR difference
inspection.

## Requirements

```bash
python -m pip install -r tools/integration_debug/requirements.txt
```

`ffmpeg` in `PATH` is used for offline NSS unjitter videos and (when `--replay`
is enabled) per-variant MP4 encoding. `--replay` additionally requires a built
`vulkan_samples` binary (and Vulkan ML emulation layers on desktop hosts without
native `VK_ARM_tensors` / `VK_ARM_data_graph`).

## Usage

### Run integration debug (offline default vs. explicit `--replay`)

```bash
# 1. Default offline integration debug (Stages 1 + 2 + index.html; auto-selects x2 or first declared ratio)
python tools/integration_debug/run_integration_debug.py DATASET_PATH \
  --technique auto \
  --sequence 0000

# 2. Multi-dataset batch in ONE shared <BATCH_ROOT> (all-NSS, all-NFRU, or mixed NSS + NFRU / mixed ratios)
python tools/integration_debug/run_integration_debug.py DATASET_A DATASET_B \
  --technique auto

# 3. Multi-dataset, multi-sequence, or later same-session runs via shared --batch-root
python tools/integration_debug/run_integration_debug.py DATASET_A --sequence 0000 --batch-root agents_output/dataset-validation-YYYYMMDD-HHMMSS
python tools/integration_debug/run_integration_debug.py DATASET_B --sequence 0001 --batch-root agents_output/dataset-validation-YYYYMMDD-HHMMSS

# 4. Follow-up variant replay or adding new datasets in place on an existing session workspace
python tools/integration_debug/run_integration_debug.py DATASET_PATH \
  --technique auto \
  --replay \
  --output-dir agents_output/dataset-validation-YYYYMMDD-HHMMSS

# 5. Full end-to-end (Stages 1..4) in one command when replay/e2e is explicitly requested
python tools/integration_debug/run_integration_debug.py DATASET_A DATASET_B \
  --technique auto \
  --replay
```

### Generate or serve `index.html`

`tools/integration_debug/generate_html_report.py` builds or serves
`<workspace>/index.html` (or a multi-dataset `<batch_root>/index.html` plus
child reports):

```bash
# Rebuild static <workspace>/index.html (or <batch_root>/index.html)
python tools/integration_debug/generate_html_report.py <WORKSPACE>

# Serve locally for raw Float32 .exr frame-by-frame pixel comparison
python tools/integration_debug/generate_html_report.py <WORKSPACE> --serve --host 127.0.0.1 --port 8765
```

### Export Visual QA diagnostic frames (Pre-Replay Input & Multi-Variant Replay)

`tools/integration_debug/export_visual_qa_frames.py` exports VLM-safe (`<= 1280px`
long edge) consecutive-frame ROI filmstrips, multi-variant comparison grids
(with full-`N` ranking + factorized axis marginals and `<= 8` representative
visual slots when `> 8` variants exist), and `MV HSV / Zero-MV / Depth` buffer
diagnostics for the Dataset Validation agent
(`.github/agents/dataset-validation.agent.md`):

```bash
# Pre-replay source input audit (no replay required)
python tools/integration_debug/export_visual_qa_frames.py <WORKSPACE> --mode input --out-subdir input_qa_frames

# Post-replay output + multi-variant ranking & comparison grid
python tools/integration_debug/export_visual_qa_frames.py <WORKSPACE> --mode replay --out-subdir visual_qa_frames

# On-demand drill-down for explicit frames and variant IDs
python tools/integration_debug/export_visual_qa_frames.py <WORKSPACE> --mode replay --frames 22 --variants v00_...,v01_...
```

When `<WORKSPACE>/reports/visual-qa.json` is written by the Visual QA workflow,
re-running `generate_html_report.py <WORKSPACE>` renders a **Visual QA &
Recommendations** section (P0/P1/P2 findings, narrowed config recommendation,
evidence thumbnails, and Verifier audit trail) directly inside `index.html`.

## Workspace layout

By default (when `--output-dir` is omitted), both single-dataset and
multi-dataset runs create a technique-neutral, dataset-centric root workspace
`agents_output/dataset-validation-<YYYYMMDD-HHMMSS>/` with per-dataset
subdirectories (`<dataset_slug>/`, or `<dataset_slug>_<sequence>/` /
`<dataset_slug>_<NN>/` when multiple sequences or same-basename dataset roots
share one batch workspace):

```text
agents_output/dataset-validation-<YYYYMMDD-HHMMSS>/
  index.html
  summary.md
  summary.json
  <dataset_slug>/
    index.html
    summary.md
    summary.json
    reports/
      spec-check.{json,md}
      motion-analysis.{json,md}
      depth-analysis.{json,md}
      jitter-analysis.{json,md}          # NSS only
      exposure-analysis.{json,md}        # NSS only
      optical-flow-analysis.{json,md}    # NFRU only
      variant-plan.{json,md}
      post-validation.{json,md}
      artifacts/
        depth/<seq>/frame_####.png
        jitter/scatter_<seq>.svg         # NSS only
        jitter_videos/<seq>/jitter/*.mp4 # NSS only
        exposure/<seq>/histogram/*.png   # NSS only
    results/
      replay-manifest.json
      replay-summary.md
      <variant_id>/config.json
      <variant_id>/replay.log
      <variant_id>/output/...
    videos/
      video-manifest.json
      video-summary.md
      <variant_id>.mp4
```
