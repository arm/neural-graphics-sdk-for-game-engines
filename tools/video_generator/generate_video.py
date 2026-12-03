#!/usr/bin/env python3
#
# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

import argparse
import json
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
    dataset_slug,
    ensure_outside_dataset,
    infer_enclosing_dataset_root,
    render_video_markdown,
    write_text_safely,
)


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Encode EXR/PNG/JPEG frame sequences or replay-manifest variants into MP4 videos.",
    )
    parser.add_argument(
        "--input-dir",
        type=Path,
        help="Input directory containing ordered .exr, .png, or .jpg/.jpeg frames.",
    )
    parser.add_argument(
        "--output",
        type=Path,
        help="Output .mp4 path when --input-dir is used.",
    )
    parser.add_argument(
        "--replay-manifest",
        type=Path,
        help="Path to replay-manifest.json for batch variant MP4 encoding.",
    )
    parser.add_argument(
        "--output-dir",
        type=Path,
        help="Output directory for generated videos and manifests.",
    )
    parser.add_argument(
        "--fps",
        type=int,
        default=30,
        help="Output video frame rate in frames per second (default: 30).",
    )
    parser.add_argument(
        "--tonemap",
        choices=("auto", "karis", "reinhard", "none"),
        default="auto",
        help="HDR-to-SDR tonemapping operator for .exr frames (default: auto).",
    )
    parser.add_argument(
        "--exposure",
        type=float,
        default=None,
        help="Exposure multiplier applied before tonemapping .exr frames (default: from JSON/config or 1.0).",
    )
    parser.add_argument(
        "--comparison-grid",
        action="store_true",
        help="Composite passing variants into a labeled comparison.mp4 grid.",
    )
    parser.add_argument(
        "--json-out",
        type=Path,
        help="Optional explicit path for video-manifest.json.",
    )
    parser.add_argument(
        "--markdown-out",
        type=Path,
        help="Optional explicit path for video-summary.md.",
    )
    return parser


def _refresh_html_reports(dataset_ws: Path | None, batch_root: Path | None) -> None:
    integration_tools = TOOLS_DIR / "integration_debug"
    if str(integration_tools) not in sys.path:
        sys.path.insert(0, str(integration_tools))
    try:
        from integration_debug.html_report import refresh_workspace_html
    except ImportError:
        return
    if dataset_ws is not None:
        refresh_workspace_html(dataset_ws, announce=False)
    if batch_root is not None:
        refresh_workspace_html(batch_root, announce=True)


def main(argv: Sequence[str] | None = None) -> int:
    parser = _build_parser()
    args = parser.parse_args(argv)

    from video_generator import (
        VideoError,
        encode_directory_to_mp4,
        generate_videos_from_manifest,
    )

    extra_reports = [
        p for p in (args.json_out, args.markdown_out) if p is not None
    ]

    if args.replay_manifest is not None:
        try:
            manifest_resolved = args.replay_manifest.expanduser().resolve()
            results_parent = manifest_resolved.parent
            replay_ws = results_parent.parent if results_parent.name == "results" else results_parent
            ds_ws: Path | None = None
            batch_ws: Path | None = None
            effective_out_dir = args.output_dir
            if replay_ws.name == "dataset-replay":
                ds_ws = replay_ws.parent
                if effective_out_dir is None:
                    effective_out_dir = ds_ws / "video-generation"
                if (ds_ws.parent / "index.html").is_file():
                    batch_ws = ds_ws.parent

            manifest = generate_videos_from_manifest(
                args.replay_manifest,
                output_dir=effective_out_dir,
                fps=args.fps,
                tonemap=args.tonemap,
                exposure=args.exposure,
                comparison_grid=args.comparison_grid,
                report_paths=extra_reports,
            )
            videos_dir = Path(manifest["output_dir"]).resolve()
            md_target = (
                args.markdown_out.expanduser()
                if args.markdown_out is not None
                else videos_dir / "video-summary.md"
            )
            if args.json_out is not None:
                write_text_safely(
                    args.json_out,
                    json.dumps(manifest, indent=2, ensure_ascii=False) + "\n",
                    label="--json-out",
                )
            write_text_safely(
                md_target,
                render_video_markdown(manifest, markdown_dir=md_target.expanduser().resolve().parent),
                label="video summary markdown",
            )
            if ds_ws is not None or batch_ws is not None:
                _refresh_html_reports(ds_ws, batch_ws)
        except (VideoError, WorkspacePathError, OSError) as error:
            print(f"ERROR: {error}", file=sys.stderr)
            return 2

        print(
            f"{manifest['status']}: {len(manifest['videos'])} video(s) written to {manifest['output_dir']}"
        )
        return 0 if manifest["status"] == "PASS" else 1

    if args.input_dir is None:
        print("ERROR: Either --input-dir or --replay-manifest is required.", file=sys.stderr)
        return 2

    try:
        input_resolved = args.input_dir.expanduser().resolve()
        if args.output is not None:
            raw_mp4 = args.output.expanduser()
            if raw_mp4.is_symlink() or raw_mp4.parent.is_symlink():
                raise WorkspacePathError(f"Refusing to write through symlink --output: {raw_mp4}")
            output_mp4 = raw_mp4.resolve()
            default_report_dir = (
                create_skill_workspace("video-generation", args.output_dir)
                if args.output_dir is not None
                else None
            )
        elif args.output_dir is not None:
            default_report_dir = create_skill_workspace("video-generation", args.output_dir)
            output_mp4 = default_report_dir / f"{dataset_slug(input_resolved)}.mp4"
        else:
            default_report_dir = create_skill_workspace("video-generation")
            output_mp4 = default_report_dir / f"{dataset_slug(input_resolved)}.mp4"

        json_target = (
            args.json_out.expanduser()
            if args.json_out is not None
            else (default_report_dir / "video-manifest.json" if default_report_dir is not None else None)
        )
        md_target = (
            args.markdown_out.expanduser()
            if args.markdown_out is not None
            else (default_report_dir / "video-summary.md" if default_report_dir is not None else None)
        )

        enclosing_dataset = infer_enclosing_dataset_root(input_resolved)
        protected_roots = [input_resolved]
        if enclosing_dataset is not None and enclosing_dataset not in protected_roots:
            protected_roots.append(enclosing_dataset)
        for root_guard in protected_roots:
            ensure_outside_dataset(output_mp4, root_guard, label="video output")
            if json_target is not None:
                ensure_outside_dataset(json_target, root_guard, label="--json-out")
            if md_target is not None:
                ensure_outside_dataset(md_target, root_guard, label="--markdown-out")

        info = encode_directory_to_mp4(
            args.input_dir,
            output_mp4,
            fps=args.fps,
            tonemap=args.tonemap,
            exposure=args.exposure,
        )
        manifest = {
            "schema_version": 1,
            "status": "PASS",
            "output_dir": str(output_mp4.parent),
            "fps": args.fps,
            "tonemap": info["tonemap"],
            "exposure": info["exposure"],
            "videos": [{"variant_id": output_mp4.stem, **info}],
            "skipped_variants": [],
            "comparison_video": None,
        }
        if json_target is not None:
            write_text_safely(
                json_target,
                json.dumps(manifest, indent=2, ensure_ascii=False) + "\n",
                dataset_root=enclosing_dataset or input_resolved,
                label="video-manifest.json",
            )
        if md_target is not None:
            write_text_safely(
                md_target,
                render_video_markdown(manifest, markdown_dir=md_target.resolve().parent),
                dataset_root=enclosing_dataset or input_resolved,
                label="video-summary.md",
            )
    except (VideoError, WorkspacePathError, OSError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2

    print(
        f"PASS: {info['output_path']} ({info['width']}x{info['height']}, "
        f"{info['frame_count']} frames @ {info['fps']} fps)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
