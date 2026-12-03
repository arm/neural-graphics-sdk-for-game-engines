#!/usr/bin/env python3
#
# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Sequence


TOOL_ROOT = Path(__file__).resolve().parent
TOOLS_DIR = TOOL_ROOT.parent
sys.path.insert(0, str(TOOL_ROOT))
sys.path.insert(0, str(TOOLS_DIR))


from common import (  # noqa: E402
    WorkspacePathError,
    create_skill_workspace,
    ensure_outside_dataset,
    render_replay_markdown,
    resolve_dataset_skill_paths,
    write_text_safely,
)


def _refresh_html_reports(
    dataset_ws: Path | None,
    batch_root: Path | None,
    *,
    dataset_root: Path | None = None,
) -> None:
    integration_tools = TOOLS_DIR / "integration_debug"
    if str(integration_tools) not in sys.path:
        sys.path.insert(0, str(integration_tools))
    try:
        from integration_debug.html_report import refresh_workspace_html
    except ImportError:
        return
    if dataset_ws is not None:
        refresh_workspace_html(dataset_ws, dataset_root=dataset_root, announce=False)
    if batch_root is not None:
        refresh_workspace_html(batch_root, announce=True)
from dataset_replay import (  # noqa: E402
    ReplayError,
    ReplayRequest,
    build_variants,
    detect_dataset_sample,
    run_replay,
)
from dataset_replay.runner import _select_scale, load_validation_report  # noqa: E402


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Run single or batch parameter-variant NSS/NFRU dataset replay without modifying the source dataset.",
    )
    parser._negative_number_matcher = re.compile(
        r"^-?\d+(?:\.\d*)?(?:[eE][+-]?\d+)?(?:,-?\d+(?:\.\d*)?(?:[eE][+-]?\d+)?)*$"
    )
    parser.add_argument("dataset_path", type=Path, help="Read-only source dataset root directory.")
    parser.add_argument(
        "--sample",
        choices=("auto", "nss", "nfru"),
        default="auto",
        help="Target SDK sample to replay (default: auto, inferred from dataset layout).",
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
        help="Optional source-step limit; default: all frames (NFRU consumes even source frames).",
    )
    parser.add_argument(
        "--jitter-scale",
        nargs="*",
        help="Jitter pairs; no values explicitly sweeps four +/-1 directions.",
    )
    parser.add_argument(
        "--mv-scale",
        nargs="*",
        help="MV pairs; no values sweeps all four +/-1 directions. Other amplitudes must be explicit.",
    )
    parser.add_argument(
        "--reverse-z",
        nargs="*",
        help="Optional ReverseZ depth-convention state override(s); no values sweeps false/true.",
    )
    parser.add_argument(
        "--flip-depth",
        nargs="*",
        help="FlipDepth pixel-transform values (uploads 1.0 - depth when true); no values sweeps false/true.",
    )
    parser.add_argument(
        "--mv-jitter-cancellation",
        nargs="*",
        help="MotionVectorsJitterCancellation overrides; no values compares false/true.",
    )
    parser.add_argument(
        "--transpose-view-projection",
        nargs="*",
        help="TransposeViewProjectionOnLoad overrides for NFRU; no values compares false/true.",
    )
    parser.add_argument(
        "--exposure",
        nargs="+",
        help="One or more positive Exposure float overrides.",
    )
    parser.add_argument(
        "--tonemap",
        nargs="+",
        help="Optional NFRU Tonemap boolean overrides (true or false).",
    )
    parser.add_argument(
        "--batch-config",
        type=Path,
        help="Optional JSON file listing explicit variant configurations.",
    )
    out_group = parser.add_mutually_exclusive_group()
    out_group.add_argument(
        "--output-dir",
        type=Path,
        help="Output workspace outside the source root (default: dataset-centric under agents_output/dataset-replay-<timestamp>).",
    )
    out_group.add_argument(
        "--batch-root",
        type=Path,
        help=(
            "Shared dataset-centric workspace root (places each dataset under "
            "<batch_root>/<dataset_slug>[_<sequence>|_<NN>]/dataset-replay/ and refreshes index.html)."
        ),
    )
    parser.add_argument(
        "--variant-plan",
        "--from-validation-report",
        dest="variant_plan",
        type=Path,
        help="Consume an existing variant-plan.json (or validation report) and replay only unresolved dimensions.",
    )
    parser.add_argument(
        "--markdown-out",
        type=Path,
        help="Optional explicit path for replay-summary.md.",
    )
    parser.add_argument(
        "--binary",
        type=Path,
        help="Optional path to vulkan_samples executable.",
    )
    parser.add_argument(
        "--vk-emul-layer-path",
        type=Path,
        help="Optional path to the Vulkan ML emulation layer package directory.",
    )
    path_group = parser.add_mutually_exclusive_group()
    path_group.add_argument(
        "--use-compute",
        action="store_true",
        help="Use a sample built with NSS_ENABLE_COMPUTE_JOB_STAGES=ON (NSS) or "
        "FRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES=ON (NFRU). With NFRU motion "
        "hints also enable OPTICALFLOW_ENABLE_COMPUTE_JOB_STAGES. Pass a compatible sample with --binary.",
    )
    path_group.add_argument(
        "--use-fragment",
        action="store_true",
        help="Select fragment path for selectable stages.",
    )
    parser.add_argument(
        "--timeout",
        type=float,
        default=600.0,
        help="Timeout in seconds per replay variant (default: 600).",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Write variant configs and manifest without executing vulkan_samples.",
    )
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = _build_parser()
    args = parser.parse_args(argv)

    dataset_root = args.dataset_path.expanduser().resolve()
    shared_batch_root: Path | None = None
    ds_ws: Path | None = None
    try:
        scale_dir = _select_scale(dataset_root, args.sequence, args.scale)
        sample = (
            detect_dataset_sample(dataset_root, scale_dir, args.sequence)
            if args.sample == "auto"
            else args.sample
        )
        if args.batch_root is not None or args.output_dir is None:
            shared_batch_root, ds_ws, output_root = resolve_dataset_skill_paths(
                batch_prefix="dataset-replay",
                dataset_path=dataset_root,
                skill_name="dataset-replay",
                sequence=args.sequence,
                batch_root=args.batch_root,
            )
        else:
            output_root = create_skill_workspace("dataset-replay", args.output_dir)
        ensure_outside_dataset(output_root, dataset_root, label="--output-dir")
        if args.markdown_out is not None:
            ensure_outside_dataset(args.markdown_out, dataset_root, label="--markdown-out")
    except (ReplayError, WorkspacePathError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2

    if (output_root / "results").exists() or (output_root / "results").is_symlink():
        print("ERROR: Replay results already exist; use a fresh --output-dir.", file=sys.stderr)
        return 2

    pre_dict = None
    validation_report_path = args.variant_plan
    if validation_report_path is not None:
        try:
            pre_dict = load_validation_report(
                validation_report_path, dataset_root, sample, args.sequence, scale_dir,
            )
        except ReplayError as error:
            print(f"ERROR: {error}", file=sys.stderr)
            return 2

    is_unreplayable = pre_dict is not None and (
        pre_dict.get("status") == "FATAL"
        or pre_dict.get("replayable") is False
        or pre_dict.get("complete_scan") is not True
    )
    if is_unreplayable:
        print(
            "ERROR: Dataset Spec Check determined this dataset has no replayable contiguous frame prefix (replayable=false); "
            "stopping before replay.",
            file=sys.stderr,
        )
        return 1
    if pre_dict is not None and pre_dict.get("status") == "FAIL":
        print(
            "Integration validation reported FAIL (semantic resource issues detected, Dataset Spec Check passed); "
            "continuing with resolved/sweep replay variants."
        )
    try:
        recommendation = (
            ((pre_dict.get("replay_recommendation") or {}).get("sequences") or {}).get(args.sequence)
            if pre_dict is not None else None
        )
        if (
            pre_dict is not None
            and recommendation is None
            and not is_unreplayable
        ):
            raise ReplayError(f"Validation report has no replay recommendation for sequence {args.sequence}")
        variants = build_variants(
            jitter_scales=args.jitter_scale,
            mv_scales=args.mv_scale,
            reverse_z_values=args.reverse_z,
            flip_depth_values=args.flip_depth,
            exposures=args.exposure,
            tonemap_values=args.tonemap,
            mv_jitter_cancellation_values=args.mv_jitter_cancellation,
            transpose_view_projection_values=args.transpose_view_projection,
            batch_config_path=args.batch_config,
            validation_recommendation=recommendation,
        )
    except (ReplayError, KeyError) as error:
        print(f"ERROR: Invalid replay recommendation or variants: {error}", file=sys.stderr)
        return 2

    use_compute = True if args.use_compute else (False if args.use_fragment else None)

    request = ReplayRequest(
        dataset_path=dataset_root,
        output_dir=output_root,
        sample=sample,
        sequence=args.sequence,
        scale=args.scale,
        frames=args.frames,
        variants=variants,
        binary_path=args.binary,
        vk_emul_layer_path=args.vk_emul_layer_path,
        use_compute=use_compute,
        timeout_seconds=args.timeout,
        dry_run=args.dry_run,
        validation_report_path=validation_report_path.expanduser().resolve() if validation_report_path else None,
    )

    try:
        manifest = run_replay(request)
        md_target = (
            args.markdown_out.expanduser()
            if args.markdown_out is not None
            else output_root / "replay-summary.md"
        )
        write_text_safely(
            md_target,
            render_replay_markdown(manifest, markdown_dir=md_target.resolve().parent),
            dataset_root=dataset_root,
            label="replay-summary.md",
        )
        if ds_ws is not None:
            _refresh_html_reports(ds_ws, shared_batch_root, dataset_root=dataset_root)
    except (ReplayError, WorkspacePathError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2

    print(
        f"Replay {manifest['status']}: {len(manifest['variants'])} variant(s) -> "
        f"{output_root / 'results' / 'replay-manifest.json'} (summary: {md_target})"
    )
    for v in manifest["variants"]:
        print(
            f"  [{v['status']}] {v['variant_id']} "
            f"(saved_frames={v['saved_frame_count']}, output={v['output_exr_dir']})"
        )
        for reason in v.get("failure_reasons", []):
            print(f"    - {reason}")

    return 0 if manifest["status"] in ("PASS", "DRY_RUN") else 1


if __name__ == "__main__":
    raise SystemExit(main())
