#!/usr/bin/env python3
#
# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys
from typing import Sequence


TOOL_ROOT = Path(__file__).resolve().parent
TOOLS_DIR = TOOL_ROOT.parent
sys.path.insert(0, str(TOOL_ROOT))
sys.path.insert(0, str(TOOLS_DIR))


from common import (  # noqa: E402
    WorkspacePathError,
    create_skill_workspace,
    ensure_outside_dataset,
    group_findings,
    render_validator_markdown,
    render_variant_plan_markdown,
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


SKILL_META: dict[str, tuple[str, str]] = {
    "spec-check": ("dataset-spec-check", "spec-check"),
    "jitter": ("jitter-analysis", "jitter-analysis"),
    "exposure": ("exposure-analysis", "exposure-analysis"),
    "motion": ("motion-analysis", "motion-analysis"),
    "depth": ("depth-analysis", "depth-analysis"),
    "optical-flow": ("optical-flow-analysis", "optical-flow-analysis"),
    "plan-variants": ("plan-variants", "variant-plan"),
}


def _add_common_dataset_options(
    subparser: argparse.ArgumentParser,
    *,
    dataset_optional: bool = False,
    include_use_case: bool = False,
) -> None:
    subparser.add_argument(
        "dataset_path",
        type=Path,
        nargs="*" if dataset_optional else "+",
        help="One or more read-only dataset roots containing numeric <sequence>.json files.",
    )
    subparser.add_argument(
        "--profile",
        default="auto",
        help="Validation profile: auto (default), nss-replay-v1, nfru-replay-v1, or nfru-replay-legacy.",
    )
    if include_use_case:
        subparser.add_argument(
            "--use-case",
            choices=("debug", "replay"),
            default="replay",
            help="Required-signal policy (default: replay).",
        )
    subparser.add_argument(
        "--scale",
        help="Dataset scale directory, for example x2 or x1_7 (default: x2, or first declared dataset ratio).",
    )
    subparser.add_argument(
        "--sequence",
        help="Optional numeric sequence identifier filter (for example 0000).",
    )
    subparser.add_argument(
        "--warning-policy",
        choices=("allow", "fail"),
        default="allow",
        help="Whether warnings are allowed or fail the command (default: allow).",
    )
    out_group = subparser.add_mutually_exclusive_group()
    out_group.add_argument(
        "--output-dir",
        "--workspace",
        dest="output_dir",
        type=Path,
        help="Output directory for JSON/Markdown reports and diagnostic artifacts.",
    )
    out_group.add_argument(
        "--batch-root",
        type=Path,
        help=(
            "Shared dataset-centric workspace root (places each dataset under "
            "<batch_root>/<dataset_slug>[_<sequence>|_<NN>]/<skill>/ and refreshes index.html)."
        ),
    )
    subparser.add_argument(
        "--json-out",
        type=Path,
        help="Optional explicit path for the JSON report.",
    )
    subparser.add_argument(
        "--markdown-out",
        type=Path,
        help="Optional explicit path for the Markdown report.",
    )


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Modular dataset specification checker and integration diagnostic analyzer.",
    )
    subparsers = parser.add_subparsers(dest="subcommand", required=True)

    spec_p = subparsers.add_parser(
        "spec-check",
        help="Validate dataset specification conformance, replay readiness, or post-replay EXR outputs.",
    )
    _add_common_dataset_options(spec_p, dataset_optional=True, include_use_case=True)
    spec_p.add_argument(
        "--prediction-dir",
        type=Path,
        help="External prediction EXR directory for post-replay output validation.",
    )
    spec_p.add_argument(
        "--expected-frames",
        help="Bounded frame count or range (for example 16 or 0-15) for post-replay validation.",
    )
    spec_p.add_argument(
        "--replay-manifest",
        type=Path,
        help="Path to replay-manifest.json for batch post-replay variant validation.",
    )

    jitter_p = subparsers.add_parser(
        "jitter",
        help="Analyze NSS jitter sequence quality, authenticity, JitterScale, and post-unjitter stability.",
    )
    _add_common_dataset_options(jitter_p)
    jitter_p.add_argument(
        "--jitter-mode",
        choices=("auto", "jittered", "unjittered"),
        default="auto",
        help="Jitter authenticity verification mode (default: auto).",
    )
    jitter_p.add_argument(
        "--diagnostic-frames",
        default="auto",
        help="Frame selection for visual diagnostics: auto, all, or ranges (default: auto).",
    )
    jitter_p.add_argument(
        "--no-visuals",
        action="store_true",
        help="Skip generating scatter SVG and unjitter comparison MP4 videos.",
    )

    exp_p = subparsers.add_parser(
        "exposure",
        help="Analyze NSS Exposure metadata/overrides and Karis-tonemapped luminance histograms.",
    )
    _add_common_dataset_options(exp_p)
    exp_p.add_argument(
        "--diagnostic-frames",
        default="auto",
        help="Frame selection for histogram diagnostics: auto, all, or ranges (default: auto).",
    )
    exp_p.add_argument(
        "--no-visuals",
        action="store_true",
        help="Skip generating histogram PNG charts.",
    )

    motion_p = subparsers.add_parser(
        "motion",
        help="Analyze MotionVectorScale, jitter cancellation, constant bias, and MV precision/quantization.",
    )
    _add_common_dataset_options(motion_p)

    depth_p = subparsers.add_parser(
        "depth",
        help="Analyze ReverseZ declaration, render Depth EXR previews, and verify ViewProjection conventions.",
    )
    _add_common_dataset_options(depth_p)
    depth_p.add_argument(
        "--no-visuals",
        action="store_true",
        help="Skip generating sampled Depth EXR visual preview PNGs.",
    )

    of_p = subparsers.add_parser(
        "optical-flow",
        help="Analyze NFRU optical-flow frame pairing (TP1/TM1 vs TP1/TM3 warp PSNR).",
    )
    _add_common_dataset_options(of_p)

    plan_p = subparsers.add_parser(
        "plan-variants",
        help="Combine atomic analysis JSON reports into a targeted replay variant-plan.json.",
    )
    plan_p.add_argument(
        "--reports",
        type=Path,
        nargs="+",
        required=True,
        help="Paths to spec-check / analysis JSON reports.",
    )
    plan_p.add_argument(
        "--dataset",
        type=Path,
        help="Optional expected source dataset root for scope verification.",
    )
    plan_p.add_argument(
        "--sequence",
        help="Optional sequence identifier filter (for example 0000).",
    )
    plan_p.add_argument(
        "--output-dir",
        type=Path,
        help="Output directory for variant-plan.json and variant-plan.md.",
    )
    plan_p.add_argument(
        "--json-out",
        type=Path,
        help="Optional explicit path for variant-plan.json.",
    )
    plan_p.add_argument(
        "--markdown-out",
        type=Path,
        help="Optional explicit path for variant-plan.md.",
    )
    return parser


def _print_cli_summary(payload: dict, json_path: Path | None, md_path: Path | None) -> None:
    if payload.get("mode") == "replay_manifest":
        summary = payload["summary"]
        print(f"{payload['status']}: {payload['replay_manifest']}")
        print(
            f"Dataset: {payload['dataset']}  "
            f"Profile: {payload['profile']}  "
            f"Variants: {summary['valid_variants']}/{summary['total_variants']} PASS"
        )
        if json_path is not None:
            print(f"JSON report: {json_path}")
        if md_path is not None:
            print(f"Markdown report: {md_path}")
        return

    summary = payload.get("summary") or {}
    findings = summary.get("findings") or {}
    print(f"{payload['status']}: {payload['dataset']}")
    print(
        f"Skill: {payload.get('skill') or payload.get('check_mode')}  "
        f"Profile: {payload['profile']}  "
        f"Scale: {payload['scale']}"
    )
    if payload.get("reason"):
        print(f"Note: {payload['reason']}")
    print(
        f"Sequences: {summary.get('sequences', 0)}  "
        f"EXR files: {summary.get('files_scanned', 0)}  "
        f"Errors: {findings.get('errors', 0)}  "
        f"Warnings: {findings.get('warnings', 0)}"
    )
    for group in group_findings(payload.get("findings") or []):
        loc = group["location"]
        frames = group["frames"]
        if len(frames) == 1:
            loc = f"{loc}:{frames[0]}"
        print(f"[{group['severity'].upper()}] {group['check_id']} ({loc}): {group['message']}")
    if json_path is not None:
        print(f"JSON report: {json_path}")
    if md_path is not None:
        print(f"Markdown report: {md_path}")


def _resolve_report_destinations(
    *,
    skill_name: str,
    file_stem: str,
    output_dir: Path | None,
    json_out: Path | None,
    markdown_out: Path | None,
    dataset_root: Path | None = None,
) -> tuple[Path | None, Path | None, Path | None]:
    resolved_dir: Path | None = None
    if output_dir is not None:
        resolved_dir = create_skill_workspace(skill_name, output_dir)
    elif json_out is None and markdown_out is None:
        resolved_dir = create_skill_workspace(skill_name)

    if dataset_root is not None and resolved_dir is not None:
        ensure_outside_dataset(resolved_dir, dataset_root, label="--output-dir")

    final_json = (
        json_out.expanduser()
        if json_out is not None
        else (resolved_dir / f"{file_stem}.json" if resolved_dir is not None else None)
    )
    final_md = (
        markdown_out.expanduser()
        if markdown_out is not None
        else (resolved_dir / f"{file_stem}.md" if resolved_dir is not None else None)
    )

    for label, candidate in (("--json-out", final_json), ("--markdown-out", final_md)):
        if candidate is None:
            continue
        if candidate.is_symlink() or candidate.parent.is_symlink():
            raise WorkspacePathError(f"Refusing to write through symlink {label}: {candidate}")
        if dataset_root is not None:
            ensure_outside_dataset(candidate, dataset_root, label=label)
        if json_out is None and candidate == final_json and (candidate.exists() or candidate.is_symlink()):
            raise WorkspacePathError(
                f"Report already exists: {candidate}. Use a fresh --output-dir or explicit output paths."
            )
    return resolved_dir, final_json, final_md


def main(argv: Sequence[str] | None = None) -> int:
    parser = _build_parser()
    args = parser.parse_args(argv)
    cmd = str(args.subcommand)
    skill_name, file_stem = SKILL_META[cmd]

    try:
        from dataset_validator import (
            ValidationError,
            VariantPlanError,
            attach_nss_diagnostics,
            build_variant_plan_from_reports,
            read_dataset_exposure_override,
            validate_dataset,
            validate_replay_manifest,
        )
    except (ImportError, OSError) as error:
        print(f"ERROR: validator dependencies could not be loaded: {error}", file=sys.stderr)
        return 2

    if cmd == "plan-variants":
        try:
            plan = build_variant_plan_from_reports(
                args.reports,
                dataset_override=args.dataset,
                sequence_filter=args.sequence,
            )
            ds_root = Path(plan["dataset"])
            _, json_path, md_path = _resolve_report_destinations(
                skill_name=skill_name,
                file_stem=file_stem,
                output_dir=args.output_dir,
                json_out=args.json_out,
                markdown_out=args.markdown_out,
                dataset_root=ds_root,
            )
            if json_path is not None:
                write_text_safely(
                    json_path,
                    json.dumps(plan, indent=2, ensure_ascii=False) + "\n",
                    dataset_root=ds_root,
                    label="variant-plan.json",
                )
            if md_path is not None:
                write_text_safely(
                    md_path,
                    render_variant_plan_markdown(plan),
                    dataset_root=ds_root,
                    label="variant-plan.md",
                )
        except (VariantPlanError, WorkspacePathError, OSError) as error:
            print(f"ERROR: {error}", file=sys.stderr)
            return 2
        print(f"Variant plan ({plan['status']}): {json_path or 'stdout'}")
        return 0 if plan["status"] in ("PASS", "FAIL") else 1

    if cmd == "spec-check" and args.replay_manifest is not None:
        try:
            ds_override = (
                args.dataset_path[0]
                if isinstance(args.dataset_path, list) and args.dataset_path
                else (args.dataset_path if isinstance(args.dataset_path, Path) else None)
            )
            profile_override = None if args.profile == "auto" else args.profile
            payload = validate_replay_manifest(
                args.replay_manifest,
                dataset_path_override=ds_override,
                profile_override=profile_override,
                expected_frames_override=args.expected_frames,
                warning_policy=args.warning_policy,
            )
            dataset_root = Path(payload["dataset"])
            default_dir = args.output_dir
            ds_ws: Path | None = None
            batch_ws: Path | None = args.batch_root.expanduser().resolve() if args.batch_root is not None else None
            if default_dir is None and args.json_out is None and args.markdown_out is None:
                manifest_dir = args.replay_manifest.expanduser().resolve().parent
                ws = manifest_dir.parent if manifest_dir.name == "results" else manifest_dir
                if ws.name == "dataset-replay":
                    ds_ws = ws.parent
                    default_dir = ds_ws / skill_name
                    if batch_ws is None and (ds_ws.parent / "index.html").is_file():
                        batch_ws = ds_ws.parent
                else:
                    default_dir = ws / "reports"
                    ds_ws = ws
            _, json_path, md_path = _resolve_report_destinations(
                skill_name=skill_name,
                file_stem="post-validation",
                output_dir=default_dir,
                json_out=args.json_out,
                markdown_out=args.markdown_out,
                dataset_root=dataset_root,
            )
            if json_path is not None:
                write_text_safely(
                    json_path,
                    json.dumps(payload, indent=2, ensure_ascii=False) + "\n",
                    dataset_root=dataset_root,
                    label="post-validation.json",
                )
            if md_path is not None:
                write_text_safely(
                    md_path,
                    render_validator_markdown(payload, markdown_dir=md_path.resolve().parent),
                    dataset_root=dataset_root,
                    label="post-validation.md",
                )
            if ds_ws is not None or batch_ws is not None:
                _refresh_html_reports(ds_ws, batch_ws, dataset_root=dataset_root)
        except (ValidationError, WorkspacePathError, OSError) as error:
            print(f"ERROR: {error}", file=sys.stderr)
            return 2
        _print_cli_summary(payload, json_path, md_path)
        return 0 if payload["status"] == "PASS" else 1

    dataset_paths = list(args.dataset_path or [])
    if not dataset_paths:
        print("ERROR: dataset_path is required.", file=sys.stderr)
        return 2
    if len(dataset_paths) > 1 and (args.json_out is not None or args.markdown_out is not None):
        print("ERROR: --json-out and --markdown-out are only supported for a single dataset.", file=sys.stderr)
        return 2

    batch_root_arg = getattr(args, "batch_root", None)
    if batch_root_arg is not None and (args.json_out is not None or args.markdown_out is not None):
        print("ERROR: --batch-root cannot be combined with --json-out or --markdown-out.", file=sys.stderr)
        return 2
    use_dataset_centric = (
        batch_root_arg is not None
        or (args.output_dir is None and args.json_out is None and args.markdown_out is None)
        or len(dataset_paths) > 1
    )

    try:
        resolved_datasets: list[Path] = []
        for raw_dataset in dataset_paths:
            dataset_root = raw_dataset.expanduser().resolve()
            if not dataset_root.is_dir():
                raise ValidationError(f"Dataset path is not a directory: {dataset_root}")
            resolved_datasets.append(dataset_root)

        shared_batch_root: Path | None = None
        if use_dataset_centric:
            shared_batch_root = create_skill_workspace(
                "dataset-validation",
                batch_root_arg or args.output_dir,
            )
            for dataset_root in resolved_datasets:
                ensure_outside_dataset(shared_batch_root, dataset_root, label="--batch-root")

        all_passed = True
        for dataset_root in resolved_datasets:

            post_prediction = cmd == "spec-check" and args.prediction_dir is not None
            effective_stem = "post-validation" if post_prediction else file_stem

            ds_ws: Path | None = None
            if use_dataset_centric:
                _, ds_ws, skill_dir = resolve_dataset_skill_paths(
                    batch_prefix="dataset-validation",
                    dataset_path=dataset_root,
                    skill_name=skill_name,
                    sequence=args.sequence,
                    batch_root=shared_batch_root,
                )
                resolved_dir, json_path, md_path = _resolve_report_destinations(
                    skill_name=skill_name,
                    file_stem=effective_stem,
                    output_dir=skill_dir,
                    json_out=None,
                    markdown_out=None,
                    dataset_root=dataset_root,
                )
            else:
                resolved_dir, json_path, md_path = _resolve_report_destinations(
                    skill_name=skill_name,
                    file_stem=effective_stem,
                    output_dir=args.output_dir,
                    json_out=args.json_out,
                    markdown_out=args.markdown_out,
                    dataset_root=dataset_root,
                )

            visual_base = resolved_dir or (
                md_path.resolve().parent
                if md_path is not None
                else (json_path.resolve().parent if json_path is not None else None)
            )
            enable_visuals = not getattr(args, "no_visuals", False) and visual_base is not None
            artifacts_dir = (visual_base / "artifacts") if enable_visuals else None

            exposure_override = (
                read_dataset_exposure_override(dataset_root)
                if not post_prediction
                else None
            )
            report = validate_dataset(
                dataset_root,
                args.profile,
                use_case=getattr(args, "use_case", "replay"),
                scale=args.scale,
                warning_policy=args.warning_policy,
                exposure_override=exposure_override,
                jitter_mode=getattr(args, "jitter_mode", "auto"),
                prediction_dir=getattr(args, "prediction_dir", None),
                expected_frames=getattr(args, "expected_frames", None),
                sequence_filter=args.sequence,
                check_mode=cmd,
                skill=skill_name,
                artifacts_dir=artifacts_dir if cmd in ("jitter", "depth") else None,
                artifact_base_dir=visual_base,
            )

            if (
                enable_visuals
                and artifacts_dir is not None
                and report.status != "NOT_APPLICABLE"
                and report.profile == "nss-replay-v1"
                and cmd in ("jitter", "exposure")
            ):
                diag_kind = "jitter" if cmd == "jitter" else "histogram"
                diag_subdir = artifacts_dir / ("jitter_videos" if cmd == "jitter" else "exposure")
                attach_nss_diagnostics(
                    report,
                    selected_diagnostics=(diag_kind,),
                    frames_selector=getattr(args, "diagnostic_frames", "auto"),
                    diagnostics_dir=diag_subdir,
                    artifact_base_dir=visual_base,
                    exposure_override=exposure_override,
                )

            payload = report.to_dict()
            if json_path is not None:
                write_text_safely(
                    json_path,
                    report.to_json(),
                    dataset_root=dataset_root,
                    label=f"{effective_stem}.json",
                )
            if md_path is not None:
                write_text_safely(
                    md_path,
                    render_validator_markdown(payload, markdown_dir=md_path.resolve().parent),
                    dataset_root=dataset_root,
                    label=f"{effective_stem}.md",
                )
            _print_cli_summary(payload, json_path, md_path)
            if ds_ws is not None:
                _refresh_html_reports(ds_ws, None, dataset_root=dataset_root)
            if report.status not in ("PASS", "NOT_APPLICABLE"):
                all_passed = False

        if shared_batch_root is not None:
            _refresh_html_reports(None, shared_batch_root)
    except (ValidationError, WorkspacePathError, OSError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2

    return 0 if all_passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
