#!/usr/bin/env python3
#
# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

"""CLI to export VLM-safe Visual QA temporal filmstrips and buffer diagnostics."""

from __future__ import annotations

import argparse
from pathlib import Path
import sys
from typing import Sequence


TOOL_ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOL_ROOT))


def _parse_frames(value: str) -> list[int]:
    frames: list[int] = []
    for part in value.split(","):
        part = part.strip()
        if not part:
            continue
        try:
            frames.append(int(part))
        except ValueError as error:
            raise argparse.ArgumentTypeError(f"Invalid frame number '{part}'.") from error
    if not frames:
        raise argparse.ArgumentTypeError("Provide at least one integer frame number.")
    return frames


def _parse_roi(value: str) -> tuple[int, int, int]:
    parts = [p.strip() for p in value.split(",")]
    if len(parts) != 3:
        raise argparse.ArgumentTypeError("Use 'cx,cy,size' (e.g. 960,540,160).")
    try:
        cx, cy, size = int(parts[0]), int(parts[1]), int(parts[2])
    except ValueError as error:
        raise argparse.ArgumentTypeError("ROI coordinates and size must be integers.") from error
    if size < 32:
        raise argparse.ArgumentTypeError("ROI size must be >= 32.")
    return cx, cy, size


def _parse_csv_list(value: str) -> list[str]:
    items = [p.strip() for p in value.split(",") if p.strip()]
    if not items:
        raise argparse.ArgumentTypeError("Provide at least one comma-separated variant_id.")
    return items


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "Export VLM-safe Visual QA PNG panels (pre-replay input audit or post-replay "
            "multi-variant comparison <=1280px, scene-cut filtered anomaly anchors, "
            "consecutive-frame ROI filmstrips, and MV/Depth buffers)."
        ),
    )
    parser.add_argument(
        "workspace",
        type=Path,
        help="Single dataset workspace or batch root containing dataset sub-workspaces.",
    )
    parser.add_argument(
        "--mode",
        choices=("auto", "input", "replay"),
        default="auto",
        help="Export mode: 'input' (pre-replay source buffers only), 'replay' (multi-variant + output), or 'auto' (default).",
    )
    parser.add_argument(
        "--out-subdir",
        default="visual_qa_frames",
        help="Output subdirectory inside each dataset workspace (default: visual_qa_frames).",
    )
    parser.add_argument(
        "--variant",
        dest="variant_id",
        help="Optional single replay variant_id to inspect.",
    )
    parser.add_argument(
        "--variants",
        dest="explicit_variants",
        type=_parse_csv_list,
        help="Optional comma-separated variant_ids (<=8) for on-demand multi-variant drill-down.",
    )
    parser.add_argument(
        "--replay-dir",
        type=Path,
        help="Optional explicit replay results directory containing replay-manifest.json.",
    )
    parser.add_argument(
        "--frames",
        type=_parse_frames,
        help="Comma-separated explicit frame numbers for on-demand drill-down (e.g. 15,414).",
    )
    parser.add_argument(
        "--roi",
        type=_parse_roi,
        help="Optional explicit ROI 'cx,cy,size' in output pixel coordinates (used with --frames).",
    )
    parser.add_argument(
        "--max-anchors",
        type=int,
        default=2,
        help="Maximum automatic anomaly anchors per dataset (default: 2).",
    )
    parser.add_argument(
        "--roi-size",
        type=int,
        default=160,
        help="Native-pixel ROI crop size (default: 160 -> 2x zoomed to 320px cells; >=256 splits 2x2 grids).",
    )
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = _build_parser()
    args = parser.parse_args(argv)

    from integration_debug.visual_qa_export import (
        VisualQaExportError,
        export_workspace_or_batch,
    )

    try:
        manifests = export_workspace_or_batch(
            args.workspace,
            mode=args.mode,
            out_subdir=args.out_subdir,
            variant_id=args.variant_id,
            explicit_variants=args.explicit_variants,
            replay_dir=args.replay_dir,
            explicit_frames=args.frames,
            explicit_roi=args.roi,
            max_anchors=args.max_anchors,
            roi_size=args.roi_size,
        )
    except VisualQaExportError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2

    for m in manifests:
        ws_name = Path(m["workspace"]).name
        anchor_str = ", ".join(f"f{a['frame']}({a['reason']})" for a in m["anchors"])
        vcount = m.get("total_variants", 0)
        print(
            f"[{ws_name}] mode={m['mode']} sample={m['sample']} variant={m['variant_id']} "
            f"(total={vcount}) cuts={len(m['scene_cuts_excluded'])} "
            f"anchors=[{anchor_str}] images={len(m['exported_images'])}"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
