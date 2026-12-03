<!--
/*
 * SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: MIT
 */
-->

# Dataset Validator

The dataset validator performs deterministic, read-only checks on NSS and
NFRU capture datasets. It validates structure, metadata, frame timelines, EXR
content, jitter, motion vectors, optional optical-flow pairing warnings,
exposure, and output resolution.

## Agent workflows

`validate_dataset.py` provides focused subcommands backing the modular dataset
skills:

- `spec-check` ([dataset-spec-check](../../.agents/skills/dataset-spec-check/SKILL.md)):
  specification conformance, replay readiness, and post-replay EXR checks.
  Only when explicitly requested by the user does the agent additionally compare
  NSS inputs against the external
  [published NSS Dataset Specification](https://github.com/arm/neural-graphics-model-gym/blob/main/docs/nss/nss_dataset_specification.md).
- `jitter` ([jitter-analysis](../../.agents/skills/jitter-analysis/SKILL.md)):
  NSS jitter sequence quality, temporal windows, pixel authenticity,
  `JitterScale` fit, post-unjitter static-edge residual shake, scatter SVG, and
  unjitter comparison MP4s.
- `exposure` ([exposure-analysis](../../.agents/skills/exposure-analysis/SKILL.md)):
  NSS `Exposure` metadata/overrides and Karis-tonemapped luminance histograms.
- `motion` ([motion-analysis](../../.agents/skills/motion-analysis/SKILL.md)):
  NSS/NFRU `MotionVectorScale`, `MotionVectorsJitterCancellation`, constant
  spatial bias, and MV numerical precision / staircase quantization checks.
- `depth` ([depth-analysis](../../.agents/skills/depth-analysis/SKILL.md)):
  declared `ReverseZ`, sampled Depth EXR visual preview PNGs, `ViewProjection`
  layout/transpose & baked-in jitter checks, and parallax convention checks.
- `optical-flow` ([optical-flow-analysis](../../.agents/skills/optical-flow-analysis/SKILL.md)):
  NFRU `optical_flow_p2` `TP1/TM1` vs. `TP1/TM3` warp PSNR pairing checks.
- `plan-variants`: merges atomic analysis JSON reports into a targeted
  `variant-plan.json` for [dataset-replay](../../.agents/skills/dataset-replay/SKILL.md).

When `--output-dir` is omitted, each standalone subcommand writes into a
dataset-centric workspace
`agents_output/dataset-validation-<YYYYMMDD-HHMMSS>/<dataset_slug>/<skill>/`
and generates `<dataset_slug>/index.html` plus a top-level `index.html` showing
only the executed stage(s). For full dataset validation, testing, and
integration debugging across spec + semantic conventions + variant planning, use
[tools/integration_debug/run_integration_debug.py](../integration_debug/README.md)
([dataset-integration-debug](../../.agents/skills/dataset-integration-debug/SKILL.md)).
See [agent workflows](../../.agents/README.md) for skill discovery and usage.

## Requirements

- Python 3.11 or newer
- The packages listed in `requirements.txt`

Install the dependencies from the SDK repository root:

```text
python -m pip install -r tools/dataset_validator/requirements.txt
```

## Usage

Run subcommands from the SDK repository root (`--profile` defaults to `auto`, or
explicit `nss-replay-v1`, `nfru-replay-v1`, `nfru-replay-legacy`):

```text
# Specification conformance & replay readiness
python tools/dataset_validator/validate_dataset.py spec-check DATASET_PATH

# Individual semantic analyses
python tools/dataset_validator/validate_dataset.py motion DATASET_PATH
python tools/dataset_validator/validate_dataset.py depth DATASET_PATH
python tools/dataset_validator/validate_dataset.py jitter DATASET_PATH
python tools/dataset_validator/validate_dataset.py exposure DATASET_PATH
python tools/dataset_validator/validate_dataset.py optical-flow DATASET_PATH

# Build a targeted replay variant plan from atomic reports
python tools/dataset_validator/validate_dataset.py plan-variants \
  --reports reports/spec-check.json reports/motion-analysis.json reports/depth-analysis.json \
  --output-dir reports
```

When `--scale` is omitted, validation selects `x2` if available, or the
dataset's first declared ratio otherwise. Pass `--scale <ratio>` (for example
`--scale x1`, `--scale x1_5`, or `--scale x2`) to validate a specific ratio in a
multi-ratio dataset.

Explicit `--json-out` overrides the default workspace location:

```text
python tools/dataset_validator/validate_dataset.py spec-check DATASET_PATH \
  --profile nfru-replay-v1 \
  --use-case debug \
  --scale x2 \
  --json-out spec-check.json
```

### Jitter authenticity verification (`--jitter-mode`)

By default (`--jitter-mode auto`), the validator cross-checks dataset naming,
`<sequence>.json` jitter declarations, and pixel-domain sub-pixel frame-to-frame
translations across consecutive frames:

- `jitter.declaration.conflict`: dataset name or `--jitter-mode` conflicts with
  the per-frame jitter offsets in `<sequence>.json`.
- `jitter.unjittered_claim.actually_jittered`: dataset is labeled or configured
  as unjittered (or has all-zero `(0, 0)` jitter metadata), but pixel-domain
  analysis detects sub-pixel camera jitter oscillation (`median_step_pixels >= 0.08`
  and `sign_flip_rate >= 0.5`).
- `jitter.jittered_claim.actually_unjittered`: dataset requires or declares
  camera jitter, but pixel-domain frames are static/unjittered
  (`median_step_pixels < 0.03`).

Auto mode accepts unjittered captures with zero per-frame jitter offsets,
including captures whose `Samples.Sequence` is still `"TiledHalton"`. That
field names a generator; it does not prove that jitter was enabled. Zero-offset
captures do not receive jitter-distribution coverage/phase warnings in auto or
unjittered mode. Requiring jitter metadata does not require nonzero jitter. Explicit
`--jitter-mode jittered` and conflicting naming or metadata still fail when
their declarations do not match the capture.

Each sequence entry in the JSON report records a `jitter_verification` summary
with `declared_state`, `observed_pixel_state`, `median_step_pixels`,
`sign_flip_rate`, `metadata_correlation`, and `sampled_frame_pairs`.
When unresolved motion axes use declared scales, this summary also records
`assumed_motion_scale_axes` and `motion_scale_multiplier`.

### Sliding temporal-window jitter coverage

In addition to full-sequence jitter range, centering, spacing, correlation, and
phase length, input validation evaluates every sliding window of consecutive
cadence-aligned frames (`temporal_window_frames = max(8, ceil(min_phase_length * 0.25))`;
gaps are never bridged across missing frames):

- `min_window_quadrants`: fewest non-axis sign quadrants (`0..4`) visited by any
  sliding temporal window, along with `worst_window_start_frame`.
- `max_window_centroid_pixels`: largest centroid offset magnitude across sliding
  windows, in render pixels.
- `repeat_frequency_cv` and `source_counts`: coefficient of variation of unique
  sample repeat counts and per-field frame selection counts
  (`QuantisedPerRatioJitter` versus `NormalizedPerRatioJitter` fallback).

For nonzero jitter sequences with at least one full sliding window, severe
temporal degeneration (`min_window_quadrants <= 1` or
`max_window_centroid_pixels >= 0.50`) emits the replayable error
`jitter.temporal_window_degeneration` (`FAIL`, `replayable: true`). Partial
local coverage (`1 < min_window_quadrants < 4`), moderate local centroid bias
(`> 0.20` pixels), or uneven repeat frequency (`repeat_frequency_cv > 0.50`
over at least one full phase) emit diagnostic warnings
(`jitter.temporal_window_coverage`, `jitter.temporal_window_centering`,
`jitter.repeat_frequency`), flagging possible local sampling bias rather than
proving runtime shake or final image-quality failure.

### NSS offline pixel diagnostics

In `jitter` and `exposure` subcommands for `nss-replay-v1`, offline visual
diagnostics are generated automatically (unless `--no-visuals` is passed)
without SDK runtime dispatches or GPU work:

```text
python tools/dataset_validator/validate_dataset.py exposure DATASET_PATH \
  --sequence 0000 --scale x2 --diagnostic-frames auto
python tools/dataset_validator/validate_dataset.py jitter DATASET_PATH \
  --sequence 0000 --scale x2 --diagnostic-frames auto
```

Use `--diagnostic-frames` (`auto` for up to 8 evenly spaced frames, `all`, a
frame index, or comma-separated ranges such as `0,4-8`, up to 256 frames per
run) to bound histogram frame selection. Artifacts are written under
`<output_dir>/artifacts/`, structured metrics and interpretations are recorded
in `sequences[].nss_diagnostics`, and top-level integration-debug runs merge all
panels and videos into `<workspace>/index.html`:

| Subdirectory | Artifacts & purpose |
|---|---|
| `exposure/<seq>/histogram/` | Raw Karis-tonemapped input (without unjittering) and 64-bin BT.709 luminance histogram (`frame_####.png`), plus `aggregate.png`. An optional positive `Exposure` in `DATASET_PATH/config.json` overrides per-frame `Exposure` metadata. |
| `jitter/` & `jitter_videos/<seq>/jitter/` | 2D phase scatter plot (`jitter/scatter_<seq>.svg`) and synchronized comparison MP4 videos across up to 64 contiguous aligned frames (`raw_jittered.mp4`, `unjittered_documented.mp4`, and `unjittered_jit_<sx>_<sy>.mp4` for candidate `JitterScale`s). |

When the full dataset fails frame-alignment checks (`FAIL`, `replayable: false`),
diagnostics automatically evaluate an in-memory contiguous aligned subset
(`window_mode: "aligned_subset"`) without copying or modifying source EXRs while
preserving the overall `FAIL` status; corrupt metadata or EXR errors block
visual generation (`status: "blocked"`). Histograms approximate public FP16
Karis tonemapping (`[0, 65504]`); motion-vector scale candidates are visually
inspected via downstream replay videos.

### Optical-flow pairing warning

When an NFRU capture contains OF, input validation compares colour
correspondences for **TP1/TM1** and **TP1/TM3**, where TM3 is the older rendered
source rather than an intervening virtual midpoint. It emits
`optical_flow.older_pair_better` with **warning** severity whenever
`PSNR(TP1/TM3) > PSNR(TP1/TM1)`. There is no minimum PSNR advantage, motion
threshold, texture threshold, or multi-frame confirmation requirement. Equal
scores, including equal perfect matches, do not warn.

| Capture layout | OF index | TP1 / TM1 / TM3 colour indices | R/G encoding |
|---|---|---|---|
| `optical_flow_p2/<sequence>/####.exr` | Odd midpoint `m` | `m+1 / m-1 / m-3` | Forward TM1-to-TP1 XY, in OF input-colour pixels |
| `optical_flow_p2/<method>/<sequence>/####.exr` | Even TM1 index `s` | `s+2 / s / s-2` | Backward TP1-to-TM1 XY, normalized UV |

For SDK OF `0005`, the normal pair is colour `0006/0004` and the older pair is
`0006/0002`; the corresponding legacy field is `0004`. All method directories
are checked independently. These layouts define explicit encodings; values
are not guessed from vector magnitude. SDK pixel units use the
[OF input-colour resolution](../../docs/NFRU/NFRU.md#internal-resolution-capping),
not its smaller output grid.

PSNR uses raw linear RGB values with the same unit peak for both comparisons.
Colours are resized to the OF grid with the existing area/bilinear helper.
Forward fields gather TP1 colour onto each candidate reference; backward
fields gather each reference onto TP1. MSE uses the same in-bounds pixel set
and all RGB channels; HDR can yield negative PSNR, but the common peak does
not affect which pair has the higher score. Temporary comparison coordinates
are processed in row tiles rather than allocated for the whole sequence.

In JSON, per-sequence `optical_flow_verification` records every OF frame, source
indices, encoding/direction, MSE/PSNR, and `warning`, `no_warning`, or
`not_compared` state. Initial/reset fields, absent TM3/other colour references,
unreadable diagnostic inputs, or no common in-bounds pixels are recorded with
reasons and an informational `optical_flow.not_compared` finding, not an
invented score or confidence verdict.

OF is optional, and partial inventories are allowed when their indices follow
the documented cadence. If present, all OF EXRs receive the existing
channel/type/dimension/finite-value/path checks; malformed files still have
normal structural validation errors. Output-only prediction validation does
not recheck source OF.

This warning is a lead to inspect colour history and synchronization, not
proof of a capture/barrier defect: occlusion, appearance changes, and OF
estimation errors can affect PSNR. Source data are never modified. The default
warning policy allows the warning; an explicitly requested
`--warning-policy fail` retains its usual warnings-blocking behavior.

### Cascade parameter resolution

Each input sequence has `parameter_resolution` for up to seven parameters:
`motion_vector_scale`, `reverse_z`, `flip_depth`, `transpose_view_projection`,
`jitter_scale`, `motion_vectors_jitter_cancellation`, and (for NFRU sequences)
`tonemap`. States are `confirmed`, `partially_confirmed` (one vector axis), or
`inconclusive`. Insufficient evidence is never proof of a convention.

**Stage A: motion direction and units.** Up to eight distributed, adjacent
source pairs are sampled, excluding resets (NSS uses consecutive frames;
NFRU uses consecutive even frames). When `MotionVectorsJitterCancellation` is
`false` (the default, where raw motion vectors are unjittered while color is
jittered), color signals are unjittered first using static/ground-truth-resolved
or documented jitter offsets before evaluating backward warps on common valid
high-gradient, moving pixels. The baseline is each frame's `MotionVectorScale`,
or `[-renderWidth, -renderHeight]` when absent. Supplied scales must contain
finite float32-representable numbers; every frame is checked, not only sampled
diagnostic pairs. For undeclared scales with raw magnitudes above one, pixel and
display-pixel unit candidates are also tested. Ground truth, when present,
adds downsampled luminance PSNR evidence.

An axis needs at least two usable pairs, 32 edge samples, motion of at least
0.15 render pixels, at least 75% pair wins, and mean warp error at least 20%
below both zero motion and the alternative axis convention. Otherwise that
axis remains unresolved. Persistent spatial median motion that worsens
static-edge alignment raises `motion.constant_bias.suspect`; genuine camera
pans are not corrected by subtracting a median.

`MotionVectorScale` in a replay **config is a multiplier**, not an absolute
pixel scale. For example, a confirmed effective scale `[renderWidth,
-renderHeight]` against the default negative-render-size baseline is emitted
as config `[-1, 1]`.

### Stage B: depth, declaration and matrix conventions

`depth_verification` distinguishes `declared_reverse_z` (JSON),
`viewproj_reverse_z` (matrix near endpoint), and `observed_depth_reverse_z`
(stored EXR values). `observed_reverse_z` remains an alias of the last field.
Row- and column-major layouts are tested independently against the near
plane; `ViewProjectionColumnMajor`, when supplied, disambiguates valid
layouts. A single valid matrix can establish layout/Z even without parallax.

The check samples at most six temporal pairs distributed over the capture.
It uses resolved MV multipliers and directly tests shader-equivalent clip Z
`depth` versus `1 - depth`, including the shader's top-down image Y to clip Y
conversion. Confirmed subpixel jitter/cancellation settings refine this
comparison. No hidden Z conversion is treated as a successful direct match.
Evidence requires:

- finite, invertible, unjittered perspective `ViewProjection` matrices and a
  matching camera near plane;
- render-sized depth and backward motion, with the captured
  `MotionVectorScale`, jitter offsets, and motion-description flags;
- at least 64 valid samples per comparison, a median candidate separation of
  at least 2 pixels, and at least 80% inliers within 0.5 pixels for one
  convention versus at most 20% for the alternative;
- at least two conclusive pairs agreeing on the observed convention.

| Result | Finding / replay action |
|---|---|
| Pixels, declaration and matrix agree | `status=match`; confirmed `ReverseZ=<declared>`, `FlipDepth=false`. |
| Pixels agree with the declaration but oppose the matrix | Error `depth.viewproj_convention.mismatch` (report `status=FAIL`, `replayable=true`), `status=viewproj_mismatch_flip_resolvable`; resolvable by replaying with confirmed `FlipDepth=true` and `ReverseZ=<viewproj_reverse_z>`. |
| Observed pixels contradict the declaration | Error `depth.reverse_z.mismatch` (report `status=FAIL`, `replayable=true`), `status=declaration_mismatch`; resolvable at replay by overriding `ReverseZ=<target>` and `FlipDepth=<observed != target>`. |
| Matrix opposes the declaration but pixels are unproven | Warning `depth.viewproj_declaration.mismatch`; compare `FlipDepth=true,false` with `ReverseZ=<viewproj_reverse_z>`. |
| No matrix reference | Inconclusive; preserve declared `ReverseZ` and `FlipDepth=false` unless explicitly overridden (or visually confirmed in Stage A). |

`ReverseZ` (effective SDK depth-inverted state) and `FlipDepth` (depth-pixel
transform `1 - depth` on upload) are independent overrides. Flipping depth
pixels does not implicitly XOR `ReverseZ`, allowing replay to correct either a
misdeclared `ReverseZ` flag (`ReverseZ` override with `FlipDepth=false`) or
inverted depth pixels relative to `ViewProjection` (`FlipDepth=true` with the
target `ReverseZ` state).

Missing matrices, insufficient camera translation, ambiguous/dynamic motion,
or otherwise inadequate evidence produce `depth.reverse_z.inconclusive`
(warning), not a guessed direction or a claim that the declaration is valid.
The depth histogram alone cannot establish near/far ordering. An invalid
non-boolean `ReverseZ` is an error; a missing legacy declaration is a warning.
Output-only validation does not re-assess the source depth convention.

### Stage C: per-axis jitter, unjittered matrices and MV cancellation

Static high-gradient pixels are registered after Stage A motion compensation.
For jitter authenticity, confirmed MV axes retain their resolved multipliers.
An unresolved axis instead uses each sampled frame's declared
`MotionVectorScale` without a correction (config multiplier `1`), provided
every sampled pair has a valid explicit scale. Warning
`jitter.motion_scale.declared` records this assumption; the normal pixel
thresholds can then classify the input as jittered, unjittered, or inconclusive.
Without complete declarations, unresolved active axes still leave authenticity
inconclusive rather than guessing a convention. Declared-scale inference does
not promote MV or jitter-scale resolution to independently confirmed evidence,
and does not relax the depth or MV-cancellation evidence requirements.
X and Y are fitted independently to metadata sample-position offsets/deltas;
sample-position jitter and raster displacement have opposite signs. The
signed correlation must be at least 0.85 in magnitude over three or more
pairs, with fitted scale near `0.5`, `1` or `2` and residual at most 0.15 render
pixels. Ground truth provides an independent same-frame registration and
four-sign de-jittered luminance PSNR comparison. Unresolved axes retain both
signs; a confirmed axis stays locked.

Independent unjittered pixel/metadata agreement confirms `JitterScale=[1,1]`.
If all supplied offsets are zero but pixels are inconclusive, evidence stays
inconclusive while exactly equivalent jitter-scale candidates collapse to one.

Perspective-center offsets are extracted independently of camera view
rotation/translation. At least four pairs with high-frequency sign changes,
correlation at least 0.98, near-unit pixel scale and residual at most 0.05 pixels
confirm baked-in projection jitter. This produces the blocking error
`metadata.viewproj.jittered`; ordinary camera motion alone is not evidence.

Cancellation compares unjittered-motion hypotheses
`raw_mv * effective_scale` and
`raw_mv * effective_scale - (current_jitter - previous_jitter)`.
The image warp also accounts for the supplied sample-position delta. The
winning hypothesis needs consistent pair wins and a separated residual;
confirming jitter-containing motion requires independent jitter evidence.
An opposite supported setting raises `motion.jitter_cancellation.mismatch`.
Missing legacy `MotionVectorsJitterCancellation` defaults to `false`.

### Replay recommendation schema

`replay_recommendation.sequences["0000"]` contains:

- `parameters`: resolution states, recommended values, candidates and confirmed
  axes for `motion_vector_scale`, `reverse_z`, `flip_depth`,
  `transpose_view_projection`, `jitter_scale`,
  `motion_vectors_jitter_cancellation`, and (on NFRU) `tonemap`;
- `resolved_config`: fully confirmed sample config overrides;
- `recommended_variants`: the minimal Cartesian product of unresolved
  candidates with confirmed values/axes fixed.

NSS does not consume `ViewProjection`, so its transpose value is `null` and
omitted from configs. An unresolved NFRU layout compares the loader default
`true` with `false`. Missing geometric evidence does not authorize a guessed
depth flip. Post-replay reports contain no new source recommendations.

### Post-replay output validation (`--prediction-dir`, `--expected-frames`, `--replay-manifest`)

Validate external replay outputs generated by `vulkan_samples` or
`tools/dataset_replay/replay_dataset.py` without modifying the source dataset:

```text
# Single variant prediction directory
python tools/dataset_validator/validate_dataset.py spec-check DATASET_PATH \
  --profile nss-replay-v1 \
  --scale x2 \
  --prediction-dir /path/to/output/nss_x2/0000 \
  --expected-frames 16 \
  --json-out post-validation.json

# Batch validation from replay-manifest.json
python tools/dataset_validator/validate_dataset.py spec-check \
  --replay-manifest agents_output/capture/results/replay-manifest.json
```

When `--prediction-dir` is provided, the `prediction` lane becomes required and
is checked for directory existence, non-empty `.exr` output set, frame timeline
alignment against `--expected-frames` (`0..K-1` for NSS; odd midpoints `2*i - 1`
excluding resets for NFRU), `R,G,B` floating-point channels, `TargetResolution` match, and finite
pixel values (no `NaN` or `Inf`).

Replay manifests must contain a non-empty list of JSON-object variants.
Malformed entries invalidate the invocation (exit code `2`); they are never
silently omitted from the validation summary or treated as passing.
An output path must be a non-empty string when supplied; other JSON types
are rejected with the same invalid-input result rather than a traceback.
Every variant needs a unique, non-empty filename-safe `variant_id`;
validation never fabricates identities for malformed entries.
The manifest dataset path must be a non-empty string. Explicit frame ranges
and indices are checked against the selected metadata timeline before ranges
are expanded; they cannot allocate storage proportional to arbitrary endpoints.
Source numeric metadata must fit the sample runtime's float32 range.

The report path must be outside the dataset root so validation remains
read-only with respect to the captured data.

Use `--warning-policy fail` when warnings must fail a CI job. The default
policy, `allow`, reports warnings but returns success when there are no errors.

Exit codes:

| Code | Meaning |
|---|---|
| `0` | Validation completed and the selected policy passed. |
| `1` | Validation completed and found errors or policy-blocking warnings. |
| `2` | The command, profile, dependency setup, output path, or invocation is invalid. |

## Profiles

| Profile | Supported use cases | Dataset contract |
|---|---|---|
| `nss-replay-v1` | `debug`, `replay` | Lock-step NSS colour, depth, and motion inputs; ground truth is optional for replay and recommended for debug. |
| `nfru-replay-legacy` | `debug`, `replay` | Legacy `motion_t-2` layout; source lanes may contain the full timeline or only replay-consumed even frames. |
| `nfru-replay-v1` | `debug`, `replay` | Source colour/depth may be full or even-only, `motion_m2` uses even frames, and optional predictions use odd midpoints. |

`debug` requires replay inputs and warns when recommended diagnostic lanes are
missing. NFRU replay uses the `ground_truth` directory as its required source
colour lane; it is not optional in that layout. Profile files are versioned JSON
documents under `profiles`; select one explicitly so validation does not guess a
dataset convention.

## Checks and report

The validator decodes numeric EXR frames in the selected profile lanes and
scale, for sequences with root metadata. It reports:

- missing, empty, non-numeric, duplicate, or misaligned EXR frame files;
- malformed metadata, frame counts, required per-frame values, camera planes,
  target resolution, and render-to-target scale;
- frame indices from non-negative integer `Frame` or `FrameNumber` fields; if
  both are present, they must agree;
- EXR readability, dimensions, channel layouts, floating-point pixel types,
  non-finite values, and configured value ranges;
- jitter presence, scale selection, pixel-space range, centering, coverage,
  valid sample count, duplicates, spacing, and X/Y correlation;
- exposure presence, finite values, and profile-specific bounds;
- constant non-zero motion fields that require a follow-up warp diagnostic.

Non-EXR sidecars, such as preview videos and notes, are outside the frame scan
and do not produce findings. A nonnumeric EXR filename produces a naming error
and sets `complete_scan` to false: it cannot be associated with the captured
timeline. This does not assert that its image content is damaged.

Named experimental directories outside supported sequence layouts are reported
as `lane.directory.excluded` information findings, not as numeric orphan
sequences. Their direct entries are not decoded or included in `files_scanned`.
Containers of supported nested lanes, such as
`optical_flow_p2/<method>/<sequence>`, are not exclusions: the nested sequence
EXRs are scanned normally. Unexpected direct EXRs in those containers remain
excluded, and nested numeric sequences without root metadata remain errors.
Only numeric sequence subdirectories establish a supported container;
a nonnumeric preview child cannot hide a numeric orphan.
Other scales and lanes not declared in the chosen profile are outside the scan scope.
`complete_scan` describes the selected scope, not every file under the dataset
root; read it together with findings, including exclusions.

### Hard errors versus diagnostic thresholds

Missing required signals, invalid metadata, frame misalignment, unreadable
images, non-finite values, and violations of the selected representation are
data errors. Jitter centering, coverage, phase length, spacing, duplicates,
correlation, constant non-zero motion, and high exposure are diagnostic
warnings, not universal correctness criteria. For example, exposure above
`1024` is a prompt to review its representation, not a hard rejection.

Repeating jitter timelines are analyzed over their inferred phase so a valid
periodic sequence is not reported as duplicate sampling. Its phase length is
inferred from observed values, not declared by `Samples.Count`, which is the
metadata frame count. Quality thresholds are heuristic and need contextual
interpretation. Only an explicit `--warning-policy fail` makes warnings block
the selected policy; it does not reclassify them as data errors.

The JSON report contains:

```text
schema_version
validator_version
dataset
profile
use_case
scale
warning_policy
jitter_mode
complete_scan
replayable
status
summary
sequences
findings
replay_recommendation
```

Top-level `sequences` is a list of sequence objects (each keyed by `"sequence"`),
while `replay_recommendation.sequences` is a dictionary mapping each sequence ID
to its `parameters`, `resolved_config`, and `recommended_variants`. Within each
sequence entry, `optical_flow_verification.lanes[]` records `name`,
`frame_count`, `compared_frames`, `warning_frames`, and per-frame `evidence`
(whereas `optical_flow.not_compared` findings list skipped frames under
`observed.frames`).

Each entry in `findings` includes `severity`, `check_id`, `message`, `sequence`,
`frame`, `path`, `observed`, `expected`, and `remediation`. Findings are
deterministically ordered. NaN and infinity observations are emitted as JSON
strings so reports remain strict JSON.

## Python interface

The command and tests use the same public interface:

```python
from dataset_validator import validate_dataset

report = validate_dataset(
    dataset_path,
    "nss-replay-v1",
    use_case="replay",
    scale="x2",
    warning_policy="allow",
)

print(report.status)
print(report.to_json())
```

When importing from an SDK checkout, add `tools/dataset_validator` to
`PYTHONPATH`, or run the command directly as shown above.

## Scope and safety

Validation is local and read-only. A structural PASS does not establish image
quality or final temporal reconstruction quality. For NSS exposure-aware
histograms and jitter comparison videos, run the `exposure` and `jitter`
subcommands (see [NSS offline pixel diagnostics](#nss-offline-pixel-diagnostics)).
For non-destructive runtime parameter-variant replay, use the
[dataset replay runner](../dataset_replay/README.md).
