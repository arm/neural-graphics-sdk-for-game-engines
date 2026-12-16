---
name: sdk-samples
description: "Build vulkan_samples, configure the Vulkan and ML emulation environment, and run bounded real-time NSS or NFRU sample smoke checks. Use when verifying real-time vulkan_samples startup, triaging sample crashes or hangs, testing windowed, headless-surface, or offscreen real-time rendering, or deploying the Android sample APK."
compatibility: "Requires Python 3.10+, CMake/Ninja, a C++20 toolchain, sample assets, and Vulkan 1.4 with native Arm ML extensions or Arm ML Emulation Layer (adb required for Android)."
---

<!-- SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com> -->
<!-- SPDX-License-Identifier: MIT -->

# SDK real-time samples

Locate the SDK root three directories above this skill and run from there. Follow
the [sample guide](../../../samples/README.md),
[SDK User Guide](../../../docs/user_guide.md#build-the-sdk), and
[compatibility matrix](../../../docs/compatibility_matrix.md) for supported
build flags, sample assets, and runtime arguments.

This skill covers **real-time scene execution** of the `nss` and `nfru` samples
only. For standalone dataset replay use [dataset-replay](../dataset-replay/SKILL.md);
for dataset validation, dataset tests, and integration debugging use
[dataset-integration-debug](../dataset-integration-debug/SKILL.md) (or
[dataset-spec-check](../dataset-spec-check/SKILL.md) for structural spec-only checks).

## 1. Build `vulkan_samples` and verify assets

Before building `vulkan_samples`, run the SDK environment preflight check and
verify sample dependencies (`samples/third_party/*`) and runtime assets
(`samples/assets/fonts/Roboto-Regular.ttf`) are present. If dependencies or
assets are missing, fetch them using the repository script (obtain permission
before network fetches):

```bash
# Preflight environment check (replace <backend> with vk_linux_x64, vk_windows_x64, or vk_android_arm)
python build.py --check-env -b vk_linux_x64 --build-samples

# Linux
bash samples/scripts/fetch_sample_dependencies.sh

# Windows
powershell -ExecutionPolicy Bypass -File samples/scripts/fetch_sample_dependencies.ps1
```

If `vulkan_samples` (or the Android APK) is missing or stale, run an incremental
build from the SDK root:

```bash
# Linux x64 (default D2D/offscreen/headless build; add -DVKB_WSI_SELECTION=XCB|WAYLAND for desktop windows)
python build.py -t Release -b vk_linux_x64 --build-samples

# Windows x64
python build.py -t Release -b vk_windows_x64 --build-samples
```

## 2. Configure Vulkan and ML emulation environment

1. Verify physical device and layer visibility with `vulkaninfo --summary`.
2. On desktop hosts requiring Vulkan ML emulation, inspect
   `deps/emulation_layer/<platform>/`. If missing, run
   `python scripts/download_emulation_layer.py` from the SDK root (ask before
   replacing an existing user-managed copy) and export the documented layer
   environment (`VK_ADD_LAYER_PATH`, `VK_INSTANCE_LAYERS`, and
   `LD_LIBRARY_PATH` on Linux or `PATH` on Windows), then re-verify with
   `vulkaninfo --summary` that `VK_LAYER_ML_Graph_Emulation` and
   `VK_LAYER_ML_Tensor_Emulation` are enumerated.
   When setting `VK_INSTANCE_LAYERS` explicitly, **`VK_LAYER_ML_Graph_Emulation`
   must appear before `VK_LAYER_ML_Tensor_Emulation`** (colon-separated `:` on
   Linux, semicolon-separated `;` on Windows).
3. Choose the surface mode deliberately and report it accurately:
   - Desktop window: requires an active display/WSI session.
   - `--headless-surface`: retains a swapchain and requires `VK_EXT_headless_surface`.
   - `--offscreen`: renders without a display, surface, or swapchain.

## 3. Run a bounded real-time check

Create `<WORKSPACE>` at `<SDK_ROOT>/agents_output/sdk-samples-<YYYYMMDD-HHMMSS>/`
(unless an explicit output directory is requested). Run a bounded smoke probe
(default: `640x360`, `10` frames, UI hidden, `--force-close`, explicit
`--log-file <WORKSPACE>/logs/<sample>.log`, finite timeout):

```bash
# Linux x64 (on Windows use ./build/samples/app/bin/release/AMD64/vulkan_samples.exe)
./build_linux_x64/Release/samples/app/bin/Release/x86_64/vulkan_samples sample nss \
  --offscreen --width 640 --height 360 \
  --hideui --stop-after-frame 10 --force-close \
  --log-file "<WORKSPACE>/logs/nss.log"
```

On Android, obtain authorization before installing
`samples/build/android_gradle/app/build/outputs/apk/release/vulkan_samples-release.apk`
or staging assets, and capture `adb logcat` for the app. Use `adb install -r`
to update the signed APK in place; once authorized, the installed APK can be
reused across real-time sample runs and dataset replay.

## 4. Verify runtime log and write report

Read the full runtime log and confirm that the requested sample (`nss` or
`nfru`) created its SDK context, rendered frames, and exited cleanly without
`VK_ERROR_*` or `[error]` lines. Write `<WORKSPACE>/sdk-samples.md` and
`<WORKSPACE>/sdk-samples.json`:

```json
{
  "status": "PASS",
  "sample": "nss",
  "surface_mode": "offscreen",
  "device": "NVIDIA RTX ...",
  "layers": ["VK_LAYER_ML_Graph_Emulation", "VK_LAYER_ML_Tensor_Emulation"],
  "frames_requested": 10,
  "exit_code": 0,
  "log_path": "logs/nss.log",
  "failure_reason": null
}
```
Use `"PASS"`, `"FAIL"`, or `"BLOCKED"` for `status`, and `"windowed"`,
`"headless-surface"`, `"offscreen"`, or `"android"` for `surface_mode`.

## Gotchas

- **Exit code `0` alone is never `PASS`**: `vulkan_samples` can exit `0` on
  argument help or early shutdown without rendering; always verify SDK context
  creation and rendered frames in `--log-file`.
- **`--offscreen` is not `--headless-surface`**: `--offscreen` bypasses
  swapchain creation completely—never report an `--offscreen` run as
  `VK_EXT_headless_surface` or swapchain coverage.
- **Windows GUI subsystem**: on Windows PowerShell, `vulkan_samples.exe` detaches
  from stdout unless waited on explicitly (`Start-Process -PassThru` +
  `WaitForExit`); always inspect `--log-file`.
