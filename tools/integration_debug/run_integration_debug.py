#!/usr/bin/env python3
#
# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

import argparse
from pathlib import Path
import re
import sys
from typing import Sequence


TOOL_ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOL_ROOT))


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "Orchestrate NSS or NFRU dataset integration debugging: by default runs "
            "Stage 1 (spec-check) and Stage 2 (offline resource analyses + variant-plan), "
            "then generates the interactive index.html report. Pass --replay when end-to-end "
            "variant replay and MP4 video generation are explicitly requested."
        ),
    )
    parser._negative_number_matcher = re.compile(
        r"^-?\d+(?:\.\d*)?(?:[eE][+-]?\d+)?(?:,-?\d+(?:\.\d*)?(?:[eE][+-]?\d+)?)*$"
    )
    parser.add_argument(
        "dataset_paths",
        type=Path,
        nargs="+",
        help="One or more read-only dataset root directories.",
    )
    parser.add_argument(
        "--technique",
        "--sample",
        dest="technique",
        choices=("auto", "nss", "nfru"),
        default="auto",
        help="Target SDK technique: auto (default), nss, or nfru.",
    )
    parser.add_argument(
        "--sequence",
        default="0000",
        help="Numeric sequence identifier (default: 0000).",
    )
    parser.add_argument(
        "--scale",
        help="Dataset scale directory or factor, for example x2 or 1.5 (default: x2, or first declared dataset ratio).",
    )
    parser.add_argument(
        "--frames",
        type=int,
        help="Optional source-step limit for bounded replay smoke checks.",
    )
    parser.add_argument(
        "--diagnostic-frames",
        default="auto",
        help="Frame selection for offline visual diagnostics (default: auto).",
    )
    parser.add_argument(
        "--fps",
        type=int,
        default=30,
        help="Frame rate for encoded variant MP4 videos (default: 30).",
    )
    parser.add_argument(
        "--video-tonemap",
        choices=("auto", "karis", "reinhard", "none"),
        default="auto",
        help="EXR tonemapping mode for variant MP4 videos (default: auto).",
    )
    parser.add_argument(
        "--jitter-scale",
        nargs="*",
        help="Optional explicit JitterScale override(s); no values sweeps +/-1 signs.",
    )
    parser.add_argument(
        "--mv-scale",
        nargs="*",
        help="Optional explicit MotionVectorScale override(s); no values sweeps +/-1 signs.",
    )
    parser.add_argument(
        "--reverse-z",
        nargs="*",
        help="Optional explicit ReverseZ depth-convention state override(s); no values sweeps false/true.",
    )
    parser.add_argument(
        "--flip-depth",
        nargs="*",
        help="Optional explicit FlipDepth pixel-transform override(s); no values sweeps false/true.",
    )
    parser.add_argument(
        "--mv-jitter-cancellation",
        nargs="*",
        help="Optional MotionVectorsJitterCancellation override(s).",
    )
    parser.add_argument(
        "--transpose-view-projection",
        nargs="*",
        help="Optional NFRU TransposeViewProjectionOnLoad override(s).",
    )
    parser.add_argument(
        "--exposure",
        nargs="+",
        help="Optional positive Exposure float override(s).",
    )
    parser.add_argument(
        "--tonemap",
        nargs="+",
        help="Optional NFRU Tonemap boolean override(s) when --replay is enabled.",
    )
    parser.add_argument(
        "--batch-config",
        type=Path,
        help="Optional JSON file listing explicit variant configurations when --replay is enabled.",
    )
    out_group = parser.add_mutually_exclusive_group()
    out_group.add_argument(
        "--output-dir",
        type=Path,
        help=(
            "Output workspace (or existing session workspace / batch root to extend in place). "
            "Defaults to agents_output/dataset-validation-<timestamp>."
        ),
    )
    out_group.add_argument(
        "--batch-root",
        type=Path,
        help=(
            "Shared batch workspace directory across multiple datasets or sequences "
            "(places each dataset under <batch_root>/<dataset_slug>[_<sequence>|_<NN>]/ and refreshes <batch_root>/index.html)."
        ),
    )
    parser.add_argument(
        "--binary",
        type=Path,
        help="Optional path to vulkan_samples executable when --replay is enabled.",
    )
    parser.add_argument(
        "--vk-emul-layer-path",
        type=Path,
        help="Optional path to Vulkan ML emulation layer package directory when --replay is enabled.",
    )
    path_group = parser.add_mutually_exclusive_group()
    path_group.add_argument(
        "--use-compute",
        action="store_true",
        help="Select compute path for selectable stages when --replay is enabled.",
    )
    path_group.add_argument(
        "--use-fragment",
        action="store_true",
        help="Select fragment path for selectable stages when --replay is enabled.",
    )
    parser.add_argument(
        "--timeout",
        type=float,
        default=600.0,
        help="Timeout in seconds per replay variant (default: 600).",
    )
    parser.add_argument(
        "--replay",
        action="store_true",
        help=(
            "Enable Stage 3 (Dataset Replay + output EXR verification) and Stage 4 "
            "(Video Generation). Disabled by default."
        ),
    )
    parser.add_argument(
        "--no-video",
        action="store_true",
        help="When --replay is enabled, skip Stage 4 Video Generation.",
    )
    parser.add_argument(
        "--dry-run-replay",
        action="store_true",
        help="Generate variant configs and replay manifest without executing vulkan_samples.",
    )
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = _build_parser()
    args = parser.parse_args(argv)

    from integration_debug import IntegrationDebugConfig, IntegrationDebugError, run_integration_debug

    use_compute = True if args.use_compute else (False if args.use_fragment else None)
    cfg = IntegrationDebugConfig(
        dataset_paths=tuple(args.dataset_paths),
        technique=args.technique,
        sequence=args.sequence,
        scale=args.scale,
        frames=args.frames,
        fps=args.fps,
        video_tonemap=args.video_tonemap,
        diagnostic_frames=args.diagnostic_frames,
        output_dir=args.output_dir,
        batch_root=args.batch_root,
        binary_path=args.binary,
        vk_emul_layer_path=args.vk_emul_layer_path,
        use_compute=use_compute,
        timeout_seconds=args.timeout,
        enable_replay=args.replay,
        enable_video=not args.no_video,
        dry_run_replay=args.dry_run_replay,
        batch_config_path=args.batch_config,
        jitter_scales=args.jitter_scale,
        mv_scales=args.mv_scale,
        reverse_z_values=args.reverse_z,
        flip_depth_values=args.flip_depth,
        exposures=args.exposure,
        tonemap_values=args.tonemap,
        mv_jitter_cancellation_values=args.mv_jitter_cancellation,
        transpose_view_projection_values=args.transpose_view_projection,
    )

    try:
        result = run_integration_debug(cfg)
    except IntegrationDebugError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2

    print(
        f"{result['skill']} ({result['status']}): "
        f"workspace={result['workspace']}  html={result['html_report']}"
    )
    return 0 if result["status"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
