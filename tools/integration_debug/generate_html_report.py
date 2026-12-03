#!/usr/bin/env python3
#
# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

import argparse
from ipaddress import IPv4Address
from pathlib import Path
import sys
from typing import Sequence


TOOL_ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOL_ROOT))


def _bind_address(value: str) -> str:
    if value.lower() == "localhost":
        return "127.0.0.1"
    try:
        return str(IPv4Address(value))
    except ValueError as error:
        raise argparse.ArgumentTypeError(
            "Use an IPv4 address, e.g. 127.0.0.1, 0.0.0.0, or a LAN IP."
        ) from error


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "Generate a self-contained HTML report (<workspace>/index.html) for dataset "
            "validation, replay variants, and video comparisons, with optional local server "
            "for raw EXR frame-by-frame pixel comparison."
        ),
    )
    parser.add_argument(
        "workspace",
        type=Path,
        help="Dataset workspace directory (or batch workspace root containing sub-workspaces).",
    )
    parser.add_argument(
        "--output",
        type=Path,
        help="Optional explicit output HTML path (default: <workspace>/index.html).",
    )
    parser.add_argument(
        "--serve",
        action="store_true",
        help="Start a local HTTP server to enable interactive raw Float32 EXR frame comparison.",
    )
    parser.add_argument(
        "--host",
        type=_bind_address,
        default="127.0.0.1",
        help="IPv4 bind address when --serve is enabled (default: 127.0.0.1).",
    )
    parser.add_argument(
        "--port",
        type=int,
        default=8765,
        help="TCP port when --serve is enabled (default: 8765).",
    )
    parser.add_argument(
        "--no-browser",
        action="store_true",
        help="Do not automatically open the browser when --serve is enabled.",
    )
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = _build_parser()
    args = parser.parse_args(argv)

    from integration_debug.html_report import (
        HtmlReportError,
        generate_workspace_html_report,
        serve_workspace_report,
    )

    try:
        if args.serve:
            serve_workspace_report(
                args.workspace,
                host=args.host,
                port=args.port,
                open_browser=not args.no_browser,
            )
            return 0

        report_path = generate_workspace_html_report(
            args.workspace,
            output_path=args.output,
        )
    except HtmlReportError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2

    print(f"HTML report generated: {report_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
