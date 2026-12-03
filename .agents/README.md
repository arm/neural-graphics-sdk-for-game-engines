<!-- SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com> -->
<!-- SPDX-License-Identifier: MIT -->

# Agent workflows

SDK skills follow the [Agent Skills](https://agentskills.io) layout under
`.agents/skills/<name>/SKILL.md`. Compatible AI coding assistants discover
`skills/<name>/SKILL.md` automatically from the SDK root (this `README.md` is a
human-facing index).

| Skill | Purpose |
|---|---|
| [sdk-validation](skills/sdk-validation/SKILL.md) | Build `sdk_unit_test`, configure Vulkan/emulation layers, run focused unit tests, or check a supplied SDK bundle. |
| [sdk-samples](skills/sdk-samples/SKILL.md) | Build `vulkan_samples`, configure Vulkan/emulation layers, and run bounded real-time NSS/NFRU sample smoke checks. |
| [dataset-replay](skills/dataset-replay/SKILL.md) | Build `vulkan_samples`, configure offscreen/emulation layers, and replay captured NSS/NFRU datasets with explicit configs or a variant plan. |
| [dataset-spec-check](skills/dataset-spec-check/SKILL.md) | Structural-only dataset specification conformance, frame timelines, metadata, EXR headers/finiteness, and post-replay output EXR checks (use only for explicit spec-only requests). |
| [video-generation](skills/video-generation/SKILL.md) | Encode EXR/PNG/JPEG frame sequences and validated replay variants into MP4 videos and optional comparison grids. |
| [jitter-analysis](skills/jitter-analysis/SKILL.md) | Analyze NSS jitter sequence quality, temporal windows, pixel authenticity, `JitterScale`, and post-unjitter residual shake. |
| [exposure-analysis](skills/exposure-analysis/SKILL.md) | Analyze NSS `Exposure` metadata/overrides and Karis-tonemapped luminance histograms. |
| [motion-analysis](skills/motion-analysis/SKILL.md) | Analyze NSS/NFRU `MotionVectorScale`, `MotionVectorsJitterCancellation`, constant bias, and MV numerical precision (banding risk). |
| [depth-analysis](skills/depth-analysis/SKILL.md) | Output declared `ReverseZ` with sampled Depth EXR visual previews and verify `ViewProjection`/parallax conventions. |
| [optical-flow-analysis](skills/optical-flow-analysis/SKILL.md) | Analyze NFRU `optical_flow_p2` `TP1/TM1` vs. `TP1/TM3` RGB warp PSNR pairing. |
| [dataset-integration-debug](skills/dataset-integration-debug/SKILL.md) | Validate, test, verify, check, or debug NSS, NFRU, or mixed datasets (offline spec-check + semantic diagnostics + `variant-plan` + `index.html` by default; `--replay` + MP4 videos on explicit request). |

For direct CLI usage without an agent, see [build.py](../build.py),
[samples/README.md](../samples/README.md),
[unit_test/README.md](../unit_test/README.md),
[tools/dataset_validator/README.md](../tools/dataset_validator/README.md),
[tools/dataset_replay/README.md](../tools/dataset_replay/README.md),
[tools/video_generator/README.md](../tools/video_generator/README.md), and
[tools/integration_debug/README.md](../tools/integration_debug/README.md).
Generated reports are written under `agents_output/` (ignored by Git).
