---
name: dataset-integration-debug
description: "Validate, test, verify, check, or debug NSS, NFRU, or mixed/unknown dataset captures via the full integration-debug pipeline: runs structural spec-check, semantic resource analyses (motion, depth, NSS jitter/exposure, or NFRU optical-flow), variant planning, and interactive index.html generation by default, plus targeted variant replay and per-variant MP4 encoding when replay, video, or e2e verification is requested. Use whenever the user asks to validate, test, verify, check, or debug dataset captures, triage upscaling or frame-interpolation visual artifacts (ghosting, shaking, banding, clipping, disocclusion, or optical-flow lag), or run end-to-end dataset validation with replay/videos (use dataset-spec-check only for explicit spec-only checks)."
compatibility: "Requires Python 3.11+, numpy, OpenEXR, Pillow, and ffmpeg on PATH; --replay additionally requires built vulkan_samples and Vulkan 1.4 / Arm ML Emulation Layer."
---

<!-- SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com> -->
<!-- SPDX-License-Identifier: MIT -->

# Dataset integration debug (NSS & NFRU)

Locate the SDK root three directories above this skill and run from there. Follow
the [integration debug guide](../../../tools/integration_debug/README.md) and
[integration troubleshooting guide](../../../docs/integration_troubleshooting.md)
for pipeline stages, overrides, and NSS/NFRU symptom interpretation.

## Prerequisites

- Verify required Python dependencies (`numpy`, `OpenEXR`, `Pillow`) and
  `ffmpeg` on `PATH` before running:
  ```bash
  python -c "import numpy, OpenEXR, PIL; print('OK')"
  ffmpeg -version
  ```
- Install Python dependencies if missing:
  `python -m pip install -r tools/integration_debug/requirements.txt`
- Ensure `ffmpeg` is available on `PATH` (used for NSS unjitter MP4s and
  `--replay` variant MP4 encoding).
- When `--replay` is enabled, run the SDK environment preflight check
  (`python build.py --check-env -b <backend> --build-samples`) and verify
  `vulkan_samples` plus any required `deps/emulation_layer/<platform>/` package
  first (see [dataset-replay](../dataset-replay/SKILL.md)). When setting
  `VK_INSTANCE_LAYERS` explicitly, **`VK_LAYER_ML_Graph_Emulation` must appear
  before `VK_LAYER_ML_Tensor_Emulation`** (`:` on Linux, `;` on Windows).

## Pipeline stages and default scope

**Intent routing:** Any general request to **validate**, **test**, **verify**,
**check**, or **debug** NSS, NFRU, or unknown/mixed dataset(s)—including
requests combining validation/testing with replay and video generation—maps to
this integration-debug pipeline, **not** standalone `dataset-spec-check`
(`dataset-spec-check` alone is reserved for explicit structural/spec-only
requests).

`run_integration_debug.py` writes into a technique-neutral, dataset-centric
workspace under
`<SDK_ROOT>/agents_output/dataset-validation-<YYYYMMDD-HHMMSS>/<dataset_slug>/`
without modifying the read-only source dataset.

**Default scope (CLI vs. `Dataset Validation` agent):** When running
`run_integration_debug.py` standalone via this skill, the CLI runs **Stages 1
and 2 (+ `index.html`)** first and keeps Stages 3 and 4 `NOT_RUN` until
`--replay` is passed (for example, when the user asks for replay, video
generation, or end-to-end `e2e` verification, or follows up after reviewing the
report). When invoked under the **`Dataset Validation` agent**
(`.github/agents/dataset-validation.agent.md`), **Stages 3 and 4 (`--replay`)
run by default** immediately after Stage A variant pruning whenever
`replayable: true` unless the user explicitly asks for `offline only` /
`no replay`.

1. **Dataset Spec Check** ([dataset-spec-check](../dataset-spec-check/SKILL.md)):
   selects `nss-replay-v1`, `nfru-replay-v1`, or `nfru-replay-legacy`, validates
   directory layout, `<sequence>.json`, frame timelines (consecutive NSS frames
   or even NFRU source frames + `Reset` flags), and EXR headers/finiteness,
   computes each sequence's replayable contiguous prefix (`replayable_range`),
   and classifies NFRU input color space (linear HDR -> Reinhard `e^2`
   `Tonemap=true`, vs already-LDR `[0, 1]` -> `Tonemap=false`) →
   `reports/spec-check.{json,md}`. When trailing frames are truncated
   (uniformly or unevenly across required lanes) while every required lane
   remains a gap-free prefix from frame `0` with at least 2 overlapping aligned
   source steps, `replayable` stays `true` and replay runs on that common
   prefix; only genuinely unreplayable failures (mid-sequence holes, missing
   frame `0`, `< 2` overlapping steps, missing required lanes, corrupt
   JSON/EXR) set `replayable: false` and stop before `Dataset Replay`.
2. **Integration Validation** (dispatched per dataset via `--technique auto`):
   - **Shared (NSS & NFRU)**:
     - [motion-analysis](../motion-analysis/SKILL.md) (`MotionVectorScale`,
       `MotionVectorsJitterCancellation`, constant bias, and MV
       quantization/banding precision) → `reports/motion-analysis.{json,md}`
     - [depth-analysis](../depth-analysis/SKILL.md) (declared `ReverseZ`,
       sampled Depth EXR visual previews, `ViewProjection` layout
       `TransposeViewProjectionOnLoad`, baked-in `ViewProjection` jitter check,
       and `FlipDepth` parallax convention) → `reports/depth-analysis.{json,md}`
   - **NSS-specific**:
     - [jitter-analysis](../jitter-analysis/SKILL.md) (sequence quality,
       temporal window, authenticity, `JitterScale`, post-unjitter residual
       shake, scatter SVG, and unjitter MP4s) → `reports/jitter-analysis.{json,md}`
     - [exposure-analysis](../exposure-analysis/SKILL.md) (`Exposure` & Karis
       luminance histograms) → `reports/exposure-analysis.{json,md}`
   - **NFRU-specific** (excludes NSS jitter/exposure, as NFRU consumes
     unjittered `presentColor` and has no SDK `exposure` parameter):
     - [optical-flow-analysis](../optical-flow-analysis/SKILL.md)
       (`optical_flow_p2` `TP1/TM1` vs. `TP1/TM3` warp PSNR pairing) →
       `reports/optical-flow-analysis.{json,md}`
   - **Variant plan**: locks confirmed axes (including locking `JitterScale=[1, 1]`
     on NFRU whenever `MotionVectorsJitterCancellation` is disabled, and
     automatically setting `Tonemap=false` on NFRU when `ground_truth` EXRs are
     already LDR `[0, 1]` instead of linear HDR requiring Reinhard `e^2`) and
     writes candidate variants to `reports/variant-plan.{json,md}`. If Stage 1
     confirmed a replayable contiguous prefix (`replayable: true`), `Dataset
     Replay` remains allowed even when Stage 2 reports semantic resource `FAIL`
     or Stage 1 reports trailing-frame truncation.
3. **Dataset Replay (explicit `--replay` only)**
   ([dataset-replay](../dataset-replay/SKILL.md)): replays candidate variants via
   `vulkan_samples --offscreen` to `results/` (bounded automatically to the
   spec-checked contiguous prefix when trailing frames are missing) and verifies
   output EXRs in `reports/post-validation.{json,md}` (`PASS` requires both
   replay execution and output EXR checks to pass; blocked automatically only if
   `replayable: false`).
4. **Video Generation (explicit `--replay` only)**
   ([video-generation](../video-generation/SKILL.md)): encodes each valid variant
   to `videos/<variant_id>.mp4` (**without** `comparison.mp4`, as `index.html`
   provides interactive split-wipe, side-by-side, and raw EXR frame inspection).

In both offline and `--replay` runs, the orchestrator generates or refreshes
`<WORKSPACE>/index.html` (and `<BATCH_ROOT>/index.html` for multi-dataset
batches) plus `summary.{md,json}`.

## Session and batch workspace rules

- **Default workspace (`dataset-validation-<YYYYMMDD-HHMMSS>`)**: the first
  dataset validation run in a session writes to
  `<SDK_ROOT>/agents_output/dataset-validation-<YYYYMMDD-HHMMSS>/<dataset_slug>/`
  with both `<dataset_slug>/index.html` and top-level `<BATCH_ROOT>/index.html`
  (never tie the top-level directory name to `nss` or `nfru`).
- **Same-session workspace reuse**: whenever an
  `agents_output/dataset-validation-<YYYYMMDD-HHMMSS>/` `<BATCH_ROOT>` already
  exists in the current session, **every subsequent dataset validation,
  integration-debug, or replay request in the same session—whether for new NSS or
  NFRU datasets or follow-up `--replay` on an earlier dataset—must reuse that
  existing `<BATCH_ROOT>`** via `--output-dir "<EXISTING_BATCH_ROOT>"` (or
  `--batch-root "<EXISTING_BATCH_ROOT>"` when per-dataset flags differ) so all
  datasets share one unified `<BATCH_ROOT>/index.html`.
- **Two or more datasets or sequences in one request (Batch mode)**: **always**
  group every dataset under **one** shared `<BATCH_ROOT>` (reusing the session's
  existing `<BATCH_ROOT>` if present) and **never** spawn multiple top-level
  folders under `agents_output/`:
  - When `--sequence` matches (and `--scale` is omitted for per-dataset
    auto-selection or shared), pass **all** dataset paths in **one**
    `run_integration_debug.py --technique auto` command.
  - When only a subset of datasets in a batch should also run replay + videos,
    first run offline `run_integration_debug.py` on **all** datasets into one
    `<BATCH_ROOT>`, then run `run_integration_debug.py --replay --output-dir "<BATCH_ROOT>"`
    on only the replay-target datasets to reuse Stages 1 & 2 in place.
  - When per-dataset flags or sequences differ, pass `--batch-root "<BATCH_ROOT>"`
    to each invocation.

## Run the supported command

```bash
# 1. Single or multi-dataset capture (default Stages 1 + 2 + index.html; auto-detects NSS vs. NFRU and x2 or first declared ratio)
python tools/integration_debug/run_integration_debug.py "<DATASET_1>" ["<DATASET_2>" ...] \
  --technique auto \
  --sequence 0000

# 2. Subsequent dataset validation or follow-up replay in the SAME session (reuse session <BATCH_ROOT>)
python tools/integration_debug/run_integration_debug.py "<DATASET_PATH>" \
  --technique auto \
  [--replay] \
  --output-dir "<EXISTING_SESSION_BATCH_ROOT>"

# 3. Full end-to-end (Stages 1..4 + index.html) in one pass ONLY when replay/e2e is explicitly requested
python tools/integration_debug/run_integration_debug.py "<DATASET_PATH>" \
  --technique auto \
  --sequence 0000 \
  --replay
```

Pass `--scale <ratio>` (for example `x1`, `x1_5`, or `x2`) only when targeting a
specific ratio in a multi-ratio capture. Read `summary.md` and `reports/*.md`
first; consult individual sub-skill `SKILL.md` files only when deeper
domain-specific troubleshooting is needed.

## Gotchas

- **Default to `--technique auto`**: passing `--technique nss` forces
  `nss-replay-v1` without auto-detection and will misclassify an uninspected
  NFRU capture; pass `--technique nss` or `--technique nfru` only when
  deliberately overriding profile inference.
- **Do not re-run offline mode on an already-populated workspace**: running
  without `--replay` against an existing dataset workspace raises an error by
  design; pass `--replay --output-dir "<EXISTING_BATCH_ROOT>"` to upgrade in place.
- **Read-only source datasets**: never write files inside `<DATASET_PATH>` or
  pass `--output-dir` pointing inside or above a source dataset tree.

## Serving `index.html` (required final step)

After `<WORKSPACE>/index.html` is generated or refreshed, use the user-input tool
to ask how the user wants to view the report:

- start a localhost-only server (`127.0.0.1`, default) via
  `python tools/integration_debug/generate_html_report.py "<WORKSPACE>" --serve --host 127.0.0.1 --no-browser`,
- start a LAN server (`0.0.0.0`), or
- keep the static `index.html` without starting an HTTP server.

Reuse an already-running server for that workspace if one is active in the
session. Bind to `0.0.0.0` only if selected, start at most one server rooted at
the top-level workspace/batch directory, and display the `http://<ip>:<port>/`
URL itself as the visible link text in the terminal response only (never link
local `index.html` filesystem paths as `[HTML report](/path/to/index.html)`).
