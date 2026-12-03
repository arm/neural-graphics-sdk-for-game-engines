<!--
/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */
-->

# Video Generator

`tools/video_generator/generate_video.py` encodes `.exr`, `.png`, or
`.jpg`/`.jpeg` frame sequences into `.mp4` videos with deterministic frame
ordering, configurable HDR-to-SDR tonemapping for `.exr` inputs, and optional
side-by-side/grid comparison videos across multiple replay variants.

## Agent workflow

The [video-generation skill](../../.agents/skills/video-generation/SKILL.md)
invokes this tool either on a single frame directory (`--input-dir`) or on a
replay manifest (`--replay-manifest <WORKSPACE>/results/replay-manifest.json`).
When `<WORKSPACE>/reports/post-validation.json` (or
`<WORKSPACE>/reports/post-validation/post-validation.json`) is present,
only variants that passed post-replay validation are encoded into MP4 videos,
and `video-manifest.json` plus `video-summary.md` are written to the output
directory. An unreadable or malformed
post-validation report fails video generation instead of disabling this gate.
The report must identify the same replay manifest and variant set, with
matching passing output directories; a report from another replay is rejected
even if its variant names happen to match.
The default video directory is `<WORKSPACE>/videos`, not `results/videos`.
Legacy manifests outside `results/` and their adjacent `post-validation/`
reports remain readable. Without a post-validation report, only replay-PASS
variants are eligible; this does not certify their EXR validity.

In replay-manifest mode, all video and report destinations, including custom
`--json-out` paths, must resolve outside the declared source
dataset. Invalid destinations fail before video encoding or report writes.

Every supplied frame is encoded; the generator has no default three-/four-frame
limit. Replay determines which frames exist, so omit the replay runner's
`--frames` option to process a complete capture. Both individual videos and
comparison grids decode and encode incrementally instead of holding a complete
sequence in memory. Grid inputs must have identical frame timelines; mismatches
fail rather than silently truncating to the shortest variant.
Image dimensions are preflighted before EXR pixel decoding or Pillow RGB
conversion. The limit is 64M pixels, aligned with the dataset validator;
multipart EXR parts count toward one aggregate limit. Oversized images fail
with a `VideoError` instead of attempting unbounded pixel allocation.

## Requirements

- Python 3.11 or newer
- NumPy and OpenEXR for EXR decoding, plus Pillow for PNG/JPEG decoding
- `ffmpeg` in `PATH`, with the `libx264` or MPEG-4 encoder available

Install the Python dependencies from the SDK repository root:

```bash
python -m pip install -r tools/video_generator/requirements.txt
```

## Usage

### Single frame directory

```bash
python tools/video_generator/generate_video.py \
  --input-dir /path/to/frames \
  --output agents_output/videos/replay.mp4 \
  --fps 30 \
  --tonemap karis \
  --exposure 1.0 \
  --json-out agents_output/videos/video-manifest.json
```

### Batch replay manifest with comparison grid

```bash
python tools/video_generator/generate_video.py \
  --replay-manifest agents_output/replay-run/results/replay-manifest.json \
  --output-dir agents_output/replay-run/videos \
  --fps 30 \
  --tonemap karis \
  --comparison-grid
```

## Tonemapping modes for `.exr` inputs

- `auto` (default): Resolves tonemapping and exposure from the replay manifest
  or dataset metadata:
  - **NSS**: Uses `karis` with the variant's `Exposure` override or the sequence
    JSON's corresponding per-frame `Exposure` value.
  - **NFRU**: Uses `none` (exposure `1.0`) when NFRU replay already applied
    Reinhard tonemapping during input loading (`Tonemap=true`) **or** when the
    source `ground_truth` EXRs are already LDR `[0, 1]`
    (`input_color_space="ldr"`, `Tonemap=false`). Uses `reinhard` with the
    sequence/config `Exposure` (defaulting to $e^2 \approx 7.389056$ when
    sequence `Exposure <= 0`) for linear HDR un-tonemapped NFRU EXRs
    (`Tonemap=false` on `hdr_linear` inputs or raw linear HDR `ground_truth`
    EXRs).
  - When encoding from `--replay-manifest`, `video-manifest.json` also records
    `reference_videos` for the dataset's `ground_truth` and `result`/`results`
    directories (when present at matching resolution), aligned to the replay
    frame timeline and encoded in the matched display color space.
  - Changing metadata exposures are applied per frame to individual videos
    and comparison tiles. NFRU interpolation `2*i-1` uses the exposure of its
    current rendered source `2*i`; already-tonemapped NFRU outputs still use
    display exposure `1.0` to avoid applying exposure twice.
  - Explicit CLI/variant/config Exposure overrides remain constant. Each
    video's `frame_exposures` records filename-to-exposure mappings when a
    varying sequence is used; `exposure` remains the scalar fallback/summary.
    New replay manifests identify actual overrides with `exposure_override`;
    legacy explicit variant exposure values remain constant for compatibility.
- `karis`: Applies exposure multiplier, Karis luma compression
  `c / (1 + luma)`, and linear-to-sRGB transfer. Recommended for linear HDR NSS
  EXR outputs.
- `reinhard`: Applies exposure multiplier, per-channel Reinhard `c / (1 + c)`,
  and linear-to-sRGB transfer.
- `none`: Applies exposure multiplier, clamps to `[0, 1]`, and applies
  linear-to-sRGB transfer. Recommended for already-tonemapped EXR outputs such
  as NFRU `R8G8B8A8_UNORM` readback EXRs.
