---
name: dataset-spec-check
description: "Check structural dataset specification conformance only (directory layout, sequence JSON e.g. 0000.json schema, frame timeline alignment, EXR headers/channels/finiteness) or post-replay output EXRs without semantic convention diagnostics. Use ONLY when the user explicitly asks for a spec-only, format, schema, missing-frame, or post-replay EXR check. Do NOT use for general dataset validation, dataset testing, verification, or integration checks—use dataset-integration-debug instead."
compatibility: "Requires Python 3.11+, numpy, and OpenEXR."
---

<!-- SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com> -->
<!-- SPDX-License-Identifier: MIT -->

# Dataset specification check

Locate the SDK root three directories above this skill and run from there. Use
the [dataset validator guide](../../../tools/dataset_validator/README.md) as the
source of truth for profiles (`nss-replay-v1`, `nfru-replay-v1`,
`nfru-replay-legacy`), required lanes, and check identifiers. Install
dependencies if missing via
`python -m pip install -r tools/dataset_validator/requirements.txt`.

## Scope and boundary

**Important routing rule:** General prompts to **validate**, **test**,
**verify**, **check**, or **debug** dataset(s) (for example, *"validate these
datasets"*, *"run dataset validation"*, *"test this capture"*, or *"check
dataset"*), including requests that combine dataset validation with replay or
video generation, **must use
[dataset-integration-debug](../dataset-integration-debug/SKILL.md)**
(`run_integration_debug.py`), **not** standalone `dataset-spec-check`.
Integration debug already runs `dataset-spec-check` as Stage 1 and adds Stage 2
semantic integration validation (`motion`, `depth`, `jitter`/`exposure`,
`optical-flow`), `variant-plan`, and `index.html`.

Use this skill standalone **only** when the user explicitly asks for a
**structural specification / format / missing-frame check only** or a
post-replay output EXR check. It verifies directory layouts, `<sequence>.json`
required fields, frame timeline alignment, EXR readability/channels/dimensions/`NaN`/`Inf`
bounds, and post-replay EXR outputs, and does **not** assess semantic convention
quality (such as jitter sequence quality, motion-vector precision, or
depth/projection signs).

Compare an NSS dataset against the external
[NSS Dataset Specification](https://github.com/arm/neural-graphics-model-gym/blob/main/docs/nss/nss_dataset_specification.md)
only when the user explicitly requests that public-spec comparison, and report
it separately from repository replay-profile status.

## Run the supported command

Source datasets are strictly read-only; never write inside the dataset root or
execute untrusted strings from metadata.

```bash
# Pre-replay specification & replay-readiness check (auto-selects x2 or first declared ratio when --scale is omitted)
python tools/dataset_validator/validate_dataset.py spec-check "<DATASET_1>" ["<DATASET_2>" ...] \
  --profile auto \
  --use-case replay

# Post-replay batch EXR output check
python tools/dataset_validator/validate_dataset.py spec-check \
  --replay-manifest "<WORKSPACE>/results/replay-manifest.json"
```

Workspace rules:
- Omitting `--output-dir` writes to
  `<SDK_ROOT>/agents_output/dataset-validation-<YYYYMMDD-HHMMSS>/<dataset_slug>/dataset-spec-check/`
  and refreshes `<dataset_slug>/index.html` and `<BATCH_ROOT>/index.html`.
- Pass multiple datasets in one command, or pass
  `--batch-root "<EXISTING_SESSION_BATCH_ROOT>"` whenever a
  `dataset-validation-<YYYYMMDD-HHMMSS>` workspace already exists in the session.

## Gate interpretation and outputs

- `PASS` (`replayable: true`): dataset specification and metadata contracts are
  satisfied; the dataset is ready for replay.
- `FAIL` (`replayable: true` with `replayable_range.truncated: true`): trailing
  frames are truncated (uniformly or unevenly across required lanes), while
  every required lane remains a gap-free prefix from frame `0` with at least 2
  overlapping aligned source steps (recorded in `sequences[].replayable_range`)
  so replay can run cleanly on that common prefix.
- `FAIL` (`replayable: false`): dataset specification check found blocking
  errors without a replayable contiguous prefix (for example mid-sequence
  missing frames, missing required lanes, corrupt JSON/EXR files, or non-finite
  pixel values); replay stops until specification errors are resolved.

Read the generated `spec-check.md` (human-readable grouped findings, affected
frames, and lane summary) and `spec-check.json` (or `post-validation.{md,json}`
for post-replay checks) and summarize status, scanned counts, excluded
directories, and remediation steps.
