---
name: exposure-analysis
description: "Analyze NSS Exposure metadata, config overrides, and Karis-tonemapped luminance distributions with per-frame and aggregate histograms to detect dark crushing or highlight saturation before int8 quantization. Use when debugging NSS exposure, overexposed or underexposed captures, crushed blacks, blown-out HDR highlights, brightness clipping, dark-scene detail loss, or auto-exposure / EV tuning."
compatibility: "Requires Python 3.11+, numpy, and OpenEXR."
---

<!-- SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com> -->
<!-- SPDX-License-Identifier: MIT -->

# NSS exposure analysis

Locate the SDK root three directories above this skill and run from there. Follow
the [dataset validator guide](../../../tools/dataset_validator/README.md) and
[NSS exposure documentation](../../../docs/NSS/NSS.md#providing-exposure-value)
for NSS preprocessing tonemapping semantics. Install dependencies if missing via
`python -m pip install -r tools/dataset_validator/requirements.txt`.

## Scope

NSS applies `Exposure` during preprocessing to Karis-tonemap linear HDR color
into `[0, 1]` SDR before int8 neural-network quantization. Poorly scaled
exposure crushes shadow detail or saturates highlights before inference. This
skill checks:

1. Per-frame `Exposure` presence, finiteness, positivity, implausible magnitudes
   (`> 1024`), and optional `<dataset>/config.json` `Exposure` overrides.
2. Offline FP16-clamped (`65504.0`), un-unjittered Karis-tonemapped BT.709
   luminance histograms (`64` bins), dark pixel fraction (`< 0.1`), bright pixel
   fraction (`> 0.9`), and negative/non-finite input counts.

## Run the supported command

```bash
# Auto-selects x2 if declared, or the dataset's first declared ratio when --scale is omitted
python tools/dataset_validator/validate_dataset.py exposure "<DATASET_1>" ["<DATASET_2>" ...] \
  --profile auto \
  --diagnostic-frames auto
```

Workspace rules:
- Omitting `--output-dir` writes to
  `<SDK_ROOT>/agents_output/dataset-validation-<YYYYMMDD-HHMMSS>/<dataset_slug>/exposure-analysis/`
  and refreshes `<dataset_slug>/index.html` and `<BATCH_ROOT>/index.html`.
- Pass multiple datasets in one command, or pass
  `--batch-root "<EXISTING_SESSION_BATCH_ROOT>"` whenever a
  `dataset-validation-<YYYYMMDD-HHMMSS>` workspace already exists in the session.

## Outputs, interpretation, and gotchas

- `exposure-analysis.md` & `exposure-analysis.json`: exposure range/source,
  dark/bright clipping percentages, findings, and interpretation notes.
- `artifacts/exposure/<seq>/histogram/aggregate.png` & `frame_####.png`:
  side-by-side Karis-tonemapped preview and 64-bin luminance histogram charts.
- **Gotcha — scene skew vs. wrong `Exposure`**: a genuinely dark cave or bright
  sky naturally skews luminance; treat elevated dark/bright fractions as
  diagnostic leads and test candidate `Exposure` values (via `--batch-config`
  or `config.json`) with [dataset-replay](../dataset-replay/SKILL.md).
- **Gotcha — NFRU**: NFRU has no SDK `exposure` API input or internal HDR
  tonemapping pass (`NOT_APPLICABLE`); metadata `Exposure` positivity for sample
  replay loading is checked by [dataset-spec-check](../dataset-spec-check/SKILL.md).
