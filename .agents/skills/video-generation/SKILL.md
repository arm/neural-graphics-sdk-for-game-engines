---
name: video-generation
description: "Encode standalone EXR, PNG, or JPEG frame sequences or existing replay manifests into MP4 videos and optional labeled comparison grids. Use when converting an existing frame directory or already-replayed manifest to MP4; when the user asks to validate, test, or debug datasets and replay + generate videos, use dataset-integration-debug with --replay instead."
compatibility: "Requires Python 3.11+, numpy, OpenEXR, Pillow, and ffmpeg on PATH."
---

<!-- SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com> -->
<!-- SPDX-License-Identifier: MIT -->

# Video generation

Locate the SDK root three directories above this skill and run from there. Use
the [video generator guide](../../../tools/video_generator/README.md) for
supported image formats (`.exr`, `.png`, `.jpg`/`.jpeg`), frame ordering,
HDR-to-SDR tonemapping (`auto`, `karis`, `reinhard`, `none`), and CLI flags.
Install Python dependencies if missing via
`python -m pip install -r tools/video_generator/requirements.txt`, and confirm
`ffmpeg` is on `PATH`.

## Inputs and scope

Collect either:

- A single frame sequence directory (`--input-dir`), with optional `--output` or
  `--output-dir` (defaults to
  `<SDK_ROOT>/agents_output/video-generation-<YYYYMMDD-HHMMSS>/`), or
- A replay manifest (`--replay-manifest <PATH>`):
  - When the manifest lives under a dataset-centric workspace
    `<BATCH_ROOT>/<dataset_slug>/dataset-replay/results/replay-manifest.json`,
    **omit `--output-dir`** so outputs write to
    `<BATCH_ROOT>/<dataset_slug>/video-generation/` and automatically refresh
    `<dataset_slug>/index.html` and `<BATCH_ROOT>/index.html`.
  - For custom non-batch workspaces, pass `--output-dir "<WORKSPACE>/videos"`.
  - Pass `--comparison-grid` when a single labeled side-by-side grid
    `comparison.mp4` is desired.

Keep all generated videos and manifests outside read-only source datasets. Rely
on `--tonemap auto` unless the user requests an explicit tonemapping operator or
exposure override, or when encoding a standalone EXR folder without sequence
metadata.

## Run the supported command

```bash
# 1. Encode a standalone frame directory (writes <slug>.mp4, video-manifest.json, video-summary.md)
python tools/video_generator/generate_video.py \
  --input-dir "<FRAME_DIR>" \
  --fps 30

# 2. Encode passing variants from a dataset-centric replay workspace (omit --output-dir to refresh index.html)
python tools/video_generator/generate_video.py \
  --replay-manifest "<BATCH_ROOT>/<dataset_slug>/dataset-replay/results/replay-manifest.json" \
  --fps 30 \
  [--comparison-grid]

# 3. Encode passing variants into an explicit custom output directory
python tools/video_generator/generate_video.py \
  --replay-manifest "<WORKSPACE>/results/replay-manifest.json" \
  --output-dir "<WORKSPACE>/videos" \
  --fps 30 \
  [--comparison-grid]
```

## Execution rules and outputs

1. **All frames, deterministic ordering**: numeric filenames sort by integer
   index; non-numeric stems use natural sort. Mixed image formats, resolution
   changes, unreadable images, or `NaN`/`Inf` EXR pixels fail deterministically.
2. **Post-replay gate**: in `--replay-manifest` mode, if
   `<WORKSPACE>/reports/post-validation.json` (or
   `reports/post-validation/post-validation.json`) exists, only `valid_variant_ids`
   are encoded and failing variants are recorded under `skipped_variants`.
3. **Artifacts**: produces `.mp4` video(s), `video-manifest.json` (structured
   metadata), and `video-summary.md` (human-readable summary). In `--input-dir`
   mode, video generation does not create `index.html` or start an HTTP server.
