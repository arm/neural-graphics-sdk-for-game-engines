---
name: sdk-validation
description: "Build sdk_unit_test, configure the Vulkan and ML emulation environment, and run focused SDK C++/Vulkan unit tests or prebuilt release bundle checks. Use when validating SDK API, backend, Vulkan layer, or NSS/NFRU component code changes, running unit_test suites, diagnosing test regressions, or checking a supplied SDK package (not for captured NSS/NFRU dataset validation or dataset tests—use dataset-integration-debug for datasets)."
compatibility: "Requires Python 3.10+, CMake/Ninja, a C++17 toolchain, and Vulkan SDK (vulkaninfo); GPU/ML tests require native VK_ARM_tensors/VK_ARM_data_graph or Arm ML Emulation Layer."
---

<!-- SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com> -->
<!-- SPDX-License-Identifier: MIT -->

# SDK validation

Locate the SDK root three directories above this skill and run from there without
requiring Git metadata. Follow [SDK User Guide - Build the SDK](../../../docs/user_guide.md#build-the-sdk),
the [compatibility matrix](../../../docs/compatibility_matrix.md), and the
[unit-test guide](../../../unit_test/README.md) as the authoritative references
for build flags, emulation-layer versions, and runner arguments.

## 1. Build `sdk_unit_test`

Inspect existing build artifacts (`./bin/sdk_unit_test` on Linux or
`./bin/sdk_unit_test.exe` on Windows, plus sibling `./bin/shader/`) first. If
missing or stale relative to the current source tree, run an incremental build
from the SDK root (defaulting to `Release` and the host platform backend unless
requested otherwise):

```bash
# Linux x64 (use -b vk_linux_arm on Linux AArch64)
python build.py -t Release -b vk_linux_x64 --build-tests

# Windows x64
python build.py -t Release -b vk_windows_x64 --build-tests
```

Record the exact build command, configuration, exit code, and build log. Confirm
the resulting test binary timestamp before running tests.

When validating C/C++ source or header changes and `clang-tidy` is available on
the host, also run diff-scoped static analysis (`python scripts/run_clang_tidy.py --configure --fetch-sample-deps --diff-base <base-rev>`,
appending `--files <new-c-cpp-files...>` for any untracked new first-party C/C++
files not yet staged in Git, `python scripts/run_clang_tidy.py --configure --fetch-sample-deps --files <changed-files...>`, or
`python scripts/run_clang_tidy.py -p <build-dir> --files <changed-files...>` when
reusing an existing compilation database with generated headers; `--fetch-sample-deps`
downloads `samples/third_party` only when the resolved scope touches `samples/` or
`sdk/tools/capture/`) using the root `.clang-tidy` configuration.

## 2. Configure Vulkan and ML emulation environment

Determine whether the selected suite needs only CPU/API validation or a
Vulkan/ML-capable device:

1. Check physical devices and layers with `vulkaninfo --summary`.
2. When running GPU/ML data-graph tests on a desktop host without native
   `VK_ARM_tensors` / `VK_ARM_data_graph`, inspect
   `deps/emulation_layer/<platform>/`. If absent, install the SDK-validated
   package via `python scripts/download_emulation_layer.py` (do not overwrite an
   existing user-managed installation without permission, and never borrow an
   unverified layer from another project).
3. Prefer the dedicated helper
   [unit_test/run_test_on_emulation_layer.py](../../../unit_test/run_test_on_emulation_layer.py)
   for emulated runs, or native `sdk_unit_test` when testing the caller's native
   Vulkan driver/layer setup. Pass `--select-device` explicitly on multi-GPU
   machines when device selection matters.

## 3. Select and execute tests

Discover available suites with `--help` and run the smallest selector covering
the target behavior (prefer named `--test <suite.case>` selectors over numeric
IDs):

- Keep subprocess isolation enabled by default and pass `--verbose` when
  diagnosing failures.
- `EXPECTED_FAIL` cases do not run unless `--expected_failure` is passed; report
  them separately, never as passes.
- Require the selected tests to actually execute: an empty match, missing
  summary, crash, or timeout is a failed or blocked check, never `PASS`.
- **Supplied SDK bundle check**: verify the extracted package layout before
  executing a smoke selector:
  - Public headers: `ffx-api/include/ffx_api/` and `sdk/include/FidelityFX/`.
  - Prebuilt SDK & NG layer binaries (when shipped): `prebuilt_binaries/`
    (`libngsdk_linux_x64.so`, `ngsdk_windows_x64.{dll,lib}`, or
    `libngsdk_android_arm.so`, plus matching
    `prebuilt_binaries/layers/<linux_x64|windows_x64|android_arm64>/` library
    and `.json` manifest).
  - Public workflows and sample sources: `.agents/skills/*/SKILL.md`, `docs/`,
    and `samples/`.
  - Optional prebuilt or freshly built `./bin/sdk_unit_test[.exe]` +
    `./bin/shader/` for smoke execution.

## 4. Output report

Write structured and human-readable results outside the source tree under
`<SDK_ROOT>/agents_output/sdk-validation-<YYYYMMDD-HHMMSS>/` (unless an explicit
output directory is provided):

- `sdk-validation.md`: concise human-readable summary (build command/status,
  Vulkan device & emulation layer setup, exact runner command,
  executed/passed/failed/expected-fail/skipped counts, and first actionable
  assertion on failure).
- `sdk-validation.json`: machine-readable record following this schema:

```json
{
  "status": "PASS",
  "backend": "vk_linux_x64",
  "configuration": "Release",
  "device": "NVIDIA RTX ...",
  "layers": ["VK_LAYER_ML_Tensor_Emulation", "VK_LAYER_ML_Graph_Emulation"],
  "selector": "nss.*",
  "counts": {
    "executed": 12,
    "passed": 12,
    "failed": 0,
    "expected_fail": 0,
    "skipped": 0
  },
  "exit_code": 0,
  "logs": {
    "build": "logs/build.log",
    "test": "logs/unit_test.log"
  }
}
```
Use `"PASS"`, `"FAIL"`, or `"BLOCKED"` for `status`.
