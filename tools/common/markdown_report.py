# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

import json
import os
from pathlib import Path
from typing import Any, Sequence


def _expected_frame_timelines(expected: Any) -> list[list[int]]:
    candidates: list[list[int]] = []
    if isinstance(expected, list) and all(isinstance(x, int) and not isinstance(x, bool) for x in expected):
        candidates.append(expected)
    elif isinstance(expected, dict):
        for val in expected.values():
            if isinstance(val, list) and all(isinstance(x, int) and not isinstance(x, bool) for x in val):
                candidates.append(val)
    return candidates


def compute_alignment_affected_frames(observed: Any, expected: Any) -> list[int]:
    if not isinstance(observed, list) or not all(isinstance(x, int) and not isinstance(x, bool) for x in observed):
        return []
    candidates = _expected_frame_timelines(expected)
    if not candidates:
        return []
    obs_set = set(observed)
    closest = min(candidates, key=lambda cand: len(obs_set ^ set(cand)))
    return sorted(obs_set ^ set(closest))


def _summarize_int_frame_list(frames: list[Any]) -> str:
    if not frames:
        return "0 frames []"
    if not all(isinstance(x, int) and not isinstance(x, bool) for x in frames):
        text = str(frames)
        return text if len(text) <= 240 else text[:240] + "..."
    if len(frames) == 1:
        return f"1 frame ({frames[0]})"
    steps = sorted({frames[i + 1] - frames[i] for i in range(len(frames) - 1)})
    if len(steps) == 1:
        return f"{len(frames)} frames ({frames[0]}..{frames[-1]}, step {steps[0]})"
    preview = ", ".join(str(x) for x in frames[:8])
    if len(frames) > 8:
        preview += f", ... {frames[-1]}"
    return f"{len(frames)} frames [{preview}]"


def _format_compact_value(value: Any, check_id: str = "", *, is_expected: bool = False) -> str:
    if check_id.endswith(".frame_alignment"):
        if isinstance(value, list) and len(value) > 12:
            return _summarize_int_frame_list(value)
        if isinstance(value, dict) and value and all(isinstance(v, list) for v in value.values()):
            return json.dumps(
                {k: _summarize_int_frame_list(v) for k, v in value.items()},
                ensure_ascii=False,
            )
    if isinstance(value, dict):
        compacted: dict[str, Any] = {}
        for k, v in value.items():
            if k in ("evidence", "frames") and isinstance(v, list) and len(v) > 5:
                compacted[k] = f"<{len(v)} entries in JSON report>"
            else:
                compacted[k] = v
        text = json.dumps(compacted, ensure_ascii=False, default=str)
    elif isinstance(value, (list, tuple)):
        text = json.dumps(value, ensure_ascii=False, default=str)
    else:
        text = str(value)
    if not is_expected and len(text) > 280:
        return text[:280] + "... (see JSON)"
    return text


def _normalize_finding_location(finding: dict[str, Any]) -> str:
    loc = str(finding.get("path") or ".")
    if finding.get("frame") is not None and loc.lower().endswith(".exr"):
        slash = loc.rfind("/")
        if slash > 0:
            loc = loc[:slash]
    return loc


def group_findings(findings: Sequence[dict[str, Any]]) -> list[dict[str, Any]]:
    grouped: dict[str, dict[str, Any]] = {}
    for finding in findings:
        if not isinstance(finding, dict):
            continue
        check_id = str(finding.get("check_id") or "unknown")
        loc = _normalize_finding_location(finding)
        key = json.dumps(
            [
                finding.get("severity"),
                check_id,
                finding.get("sequence"),
                loc,
                finding.get("message"),
                finding.get("expected"),
                finding.get("remediation"),
            ],
            sort_keys=True,
            default=str,
        )
        group = grouped.get(key)
        if group is None:
            group = {
                "severity": str(finding.get("severity") or "info"),
                "check_id": check_id,
                "sequence": finding.get("sequence"),
                "location": loc,
                "message": str(finding.get("message") or ""),
                "expected": finding.get("expected"),
                "remediation": finding.get("remediation"),
                "frames": [],
                "observed_list": [],
            }
            grouped[key] = group
        if check_id.endswith(".frame_alignment"):
            for af in compute_alignment_affected_frames(finding.get("observed"), finding.get("expected")):
                if af not in group["frames"]:
                    group["frames"].append(af)
        frame = finding.get("frame")
        if isinstance(frame, int) and not isinstance(frame, bool) and frame not in group["frames"]:
            group["frames"].append(frame)
        group["observed_list"].append(finding.get("observed"))
    return list(grouped.values())


_SPEC_CHECK_EXPOSURE_IDS = frozenset({
    "exposure.missing",
    "exposure.invalid",
    "exposure.non_finite",
    "exposure.non_positive",
    "exposure.out_of_range",
})


def is_spec_check_finding(check_id: Any) -> bool:
    """Return True when a check_id belongs to Stage 1 (Dataset Spec Check) rather than Stage 2 semantic analysis."""
    cid = str(check_id or "")
    if cid == "metadata.viewproj.jittered":
        return False
    if cid.startswith(("metadata.", "lane.", "exr.", "dimensions.", "file.", "dataset.")):
        return True
    return cid in _SPEC_CHECK_EXPOSURE_IDS


def count_grouped_findings(findings: Sequence[dict[str, Any]]) -> tuple[int, int, int]:
    """Return (errors, warnings, infos) counted over deduplicated/grouped findings."""
    groups = group_findings(findings)
    errors = sum(1 for g in groups if g["severity"] in ("fatal", "error"))
    warnings = sum(1 for g in groups if g["severity"] == "warning")
    infos = sum(1 for g in groups if g["severity"] == "info")
    return errors, warnings, infos


def evaluate_integration_report_status(
    report: dict[str, Any],
    *,
    exclude_spec_check: bool = True,
) -> str:
    """Derive Stage 2 status for an integration sub-report while honoring warning_policy."""
    raw_status = str(report.get("status") or "PASS")
    if raw_status == "NOT_APPLICABLE":
        return "NOT_APPLICABLE"
    findings = report.get("findings")
    if not isinstance(findings, list):
        return "FAIL" if raw_status in ("FAIL", "FATAL") else "PASS"

    excluded_spec_issue = False
    semantic_findings: list[dict[str, Any]] = []
    for f in findings:
        if not isinstance(f, dict):
            continue
        if exclude_spec_check and is_spec_check_finding(f.get("check_id")):
            if f.get("severity") in ("fatal", "error") or (
                report.get("warning_policy") == "fail" and f.get("severity") == "warning"
            ):
                excluded_spec_issue = True
            continue
        semantic_findings.append(f)

    err_count, warn_count, _ = count_grouped_findings(semantic_findings)
    if err_count > 0:
        return "FAIL"
    if report.get("warning_policy") == "fail" and warn_count > 0:
        return "FAIL"
    if raw_status in ("FAIL", "FATAL") and not excluded_spec_issue:
        return "FAIL"
    return "PASS"


def render_findings_markdown(findings: Sequence[dict[str, Any]]) -> list[str]:
    groups = group_findings(findings)
    if not groups:
        return ["No errors or warnings reported."]

    lines: list[str] = []
    for group in groups:
        severity = group["severity"].upper()
        check_id = group["check_id"]
        loc = group["location"]
        seq = group.get("sequence")
        seq_prefix = f"seq `{seq}` · " if seq is not None else ""
        frames = group["frames"]
        if len(frames) == 1:
            loc = f"{loc}:{frames[0]}"
        lines.append(f"- **[{severity}]** {group['message']} (`{check_id}`, {seq_prefix}`{loc}`)")
        if len(frames) > 1:
            preview = ", ".join(str(f) for f in frames[:24])
            if len(frames) > 24:
                preview += f", ... ({len(frames)} frames total)"
            lines.append(f"  - **Affected frames ({len(frames)})**: `{preview}`")
        if group.get("expected") is not None:
            lines.append(
                f"  - **Expected**: `{_format_compact_value(group['expected'], check_id, is_expected=True)}`"
            )
        obs_list = group["observed_list"]
        non_none = [o for o in obs_list if o is not None]
        if non_none:
            distinct = {json.dumps(o, sort_keys=True, default=str) for o in non_none}
            if len(distinct) == 1:
                lines.append(f"  - **Observed**: `{_format_compact_value(non_none[0], check_id)}`")
            else:
                lines.append(
                    f"  - **Observed**: `{len(non_none)}` per-frame entries (first: `{_format_compact_value(non_none[0], check_id)}`; full list in JSON)"
                )
        if group.get("remediation"):
            lines.append(f"  - **Remediation**: {group['remediation']}")
    return lines


def _rel_link(target: str | Path, markdown_dir: Path | None) -> str:
    target_str = str(target)
    if markdown_dir is None:
        return Path(target_str).as_posix()
    candidate = Path(target_str)
    if not candidate.is_absolute():
        return candidate.as_posix()
    try:
        return Path(os.path.relpath(candidate.resolve(), markdown_dir.resolve())).as_posix()
    except (OSError, ValueError):
        return candidate.as_posix()


def render_validator_markdown(
    payload: dict[str, Any],
    *,
    title: str | None = None,
    markdown_dir: Path | None = None,
) -> str:
    if payload.get("mode") == "replay_manifest":
        summary = payload.get("summary") or {}
        lines = [
            f"# {title or 'Post-Replay Output Validation'}",
            "",
            f"- **Status**: `{payload.get('status')}`",
            f"- **Dataset**: `{payload.get('dataset')}`",
            f"- **Profile**: `{payload.get('profile')}` (`{payload.get('scale', 'x2')}`, sequence `{payload.get('sequence', '0000')}`)",
            f"- **Replay Manifest**: `{_rel_link(payload.get('replay_manifest', ''), markdown_dir)}`",
            f"- **Valid Variants**: `{summary.get('valid_variants', 0)} / {summary.get('total_variants', 0)}` (scanned `{summary.get('files_scanned', 0)}` EXR files)",
            "",
            "## Variant Results",
            "",
            "| Variant | Replay | Output Validation | Frames | Dimensions |",
            "|---|---|---|---|---|",
        ]
        for variant in payload.get("variants") or []:
            dims = variant.get("dimensions")
            dim_str = f"{dims['width']}x{dims['height']}" if isinstance(dims, dict) else "N/A"
            lines.append(
                f"| `{variant.get('variant_id')}` | `{variant.get('replay_status')}` | `{variant.get('status')}` | `{variant.get('frame_count', 0)}` | `{dim_str}` |"
            )
        variant_findings = [
            {**f, "path": f"{v.get('variant_id')}/{f.get('path') or '.'}"}
            for v in payload.get("variants") or []
            for f in v.get("findings") or []
            if isinstance(f, dict)
        ]
        if variant_findings:
            lines.extend(["", "## Variant Findings", "", *render_findings_markdown(variant_findings)])
        return "\n".join(lines) + "\n"

    skill = str(payload.get("skill") or payload.get("check_mode") or "dataset-validation")
    heading = title or {
        "spec-check": "Dataset Specification & Replay Readiness Report",
        "dataset-spec-check": "Dataset Specification & Replay Readiness Report",
        "jitter": "NSS Jitter Analysis Report",
        "jitter-analysis": "NSS Jitter Analysis Report",
        "exposure": "NSS Exposure & Luminance Analysis Report",
        "exposure-analysis": "NSS Exposure & Luminance Analysis Report",
        "motion": "Motion Vector Analysis Report",
        "motion-analysis": "Motion Vector Analysis Report",
        "depth": "Depth & ViewProjection Convention Analysis Report",
        "depth-analysis": "Depth & ViewProjection Convention Analysis Report",
        "optical-flow": "NFRU Optical Flow Pairing Analysis Report",
        "optical-flow-analysis": "NFRU Optical Flow Pairing Analysis Report",
    }.get(skill, "Dataset Diagnostic Report")

    summary = payload.get("summary") or {}
    finding_counts = summary.get("findings") or {}
    lines = [
        f"# {heading}",
        "",
        f"- **Status**: `{payload.get('status')}`"
        + (f" (`replayable={payload.get('replayable')}`)" if "replayable" in payload else ""),
        f"- **Dataset**: `{payload.get('dataset')}`",
        f"- **Profile**: `{payload.get('profile')}` · **Scale**: `{payload.get('scale')}` · **Use case**: `{payload.get('use_case', 'replay')}`",
        f"- **Summary**: `{summary.get('sequences', 0)}` sequence(s), `{summary.get('files_scanned', 0)}` EXR file(s) scanned, "
        f"`{finding_counts.get('errors', 0)}` error(s), `{finding_counts.get('warnings', 0)}` warning(s), `{finding_counts.get('info', 0)}` info",
    ]
    if payload.get("reason"):
        lines.append(f"- **Note**: {payload['reason']}")

    for seq_entry in payload.get("sequences") or []:
        if not isinstance(seq_entry, dict):
            continue
        seq_id = seq_entry.get("sequence", "0000")
        lines.extend(["", f"## Sequence `{seq_id}` ({seq_entry.get('frame_count', 0)} metadata frames)"])
        rr = seq_entry.get("replayable_range")
        if isinstance(rr, dict):
            if rr.get("replayable"):
                prefix_note = (
                    f"prefix `{rr.get('contiguous_prefix_steps')}` / `{rr.get('declared_steps')}` source steps "
                    f"(frames `{rr.get('first_frame')}..{rr.get('last_frame')}`)"
                    if rr.get("truncated")
                    else f"all `{rr.get('contiguous_prefix_steps')}` source steps (frames `{rr.get('first_frame')}..{rr.get('last_frame')}`)"
                )
                lines.append(f"- **Replayable Range**: `replayable=True` — {prefix_note}")
            else:
                lines.append("- **Replayable Range**: `replayable=False` (no valid contiguous prefix)")

        lanes = seq_entry.get("lanes") or []
        if lanes and skill in ("spec-check", "dataset-spec-check", "all", "dataset-validation"):
            lines.extend([
                "",
                "### Resource Lanes",
                "",
                "| Lane | Path | Frames | Cadence | Dimensions | Channels |",
                "|---|---|---|---|---|---|",
            ])
            for lane in lanes:
                dims = lane.get("dimensions")
                dim_str = f"{dims['width']}x{dims['height']}" if isinstance(dims, dict) else "N/A"
                chans = ", ".join("/".join(layout) for layout in (lane.get("channel_layouts") or []))
                lines.append(
                    f"| `{lane.get('name')}` | `{lane.get('path')}` | `{lane.get('frame_count')}` (`{lane.get('first_frame')}..{lane.get('last_frame')}`) | `{lane.get('cadence')}` | `{dim_str}` | `{chans}` |"
                )

        # Motion summary (including MV precision / quantization)
        param_res = seq_entry.get("parameter_resolution") or {}
        mv_res = param_res.get("motion_vector_scale")
        mv_prec = seq_entry.get("motion_precision")
        if isinstance(mv_res, dict) or isinstance(mv_prec, dict):
            lines.extend(["", "### Motion Vector Analysis", ""])
            if isinstance(mv_res, dict):
                lines.append(
                    f"- **`MotionVectorScale` multiplier**: `{mv_res.get('value')}` (status: `{mv_res.get('status')}`, candidates: `{mv_res.get('candidates')}`)"
                )
                if mv_res.get("recommended_motion_vector_scale") is not None:
                    lines.append(
                        f"- **Effective pixel scale**: `{mv_res.get('recommended_motion_vector_scale')}`"
                    )
                lines.append(
                    f"- **Constant spatial bias suspect**: `{mv_res.get('constant_bias_suspect', False)}`"
                )
            cancel_res = param_res.get("motion_vectors_jitter_cancellation")
            if isinstance(cancel_res, dict):
                lines.append(
                    f"- **`MotionVectorsJitterCancellation`**: `{cancel_res.get('value')}` (status: `{cancel_res.get('status')}`, candidates: `{cancel_res.get('candidates')}`)"
                )
            if isinstance(mv_prec, dict):
                lines.append(
                    f"- **MV Precision / Quantization**: status `{mv_prec.get('status')}`"
                    + (
                        f", step quantum `{mv_prec.get('quantum_render_pixels')}` render px, "
                        f"plateau ratio `{mv_prec.get('plateau_ratio')}`, "
                        f"est. effective bits `{mv_prec.get('estimated_effective_bits')}`"
                        if mv_prec.get("quantum_render_pixels") is not None
                        else f" ({mv_prec.get('reason', 'not assessed')})"
                    )
                )

        # Depth & ViewProjection summary + visual previews
        depth_ver = seq_entry.get("depth_verification")
        if isinstance(depth_ver, dict):
            lines.extend(["", "### Depth & ViewProjection Analysis", ""])
            lines.append(
                f"- **Declared `ReverseZ` (`{seq_id}.json`)**: `{depth_ver.get('declared_reverse_z')}`"
            )
            lines.append(
                f"- **Matrix near-plane `ReverseZ` (`viewproj_reverse_z`)**: `{depth_ver.get('viewproj_reverse_z')}` "
                f"(layout status: `{(depth_ver.get('projection_reference') or {}).get('status', 'n/a')}`)"
            )
            lines.append(
                f"- **Observed parallax `ReverseZ` (`observed_depth_reverse_z`)**: `{depth_ver.get('observed_depth_reverse_z')}` "
                f"(status: `{depth_ver.get('status')}`)"
            )
            vp_jit = seq_entry.get("viewproj_jitter_verification") or seq_entry.get("viewproj_jitter")
            if isinstance(vp_jit, dict):
                lines.append(f"- **Unjittered `ViewProjection` check**: `{vp_jit.get('status')}`")
            flip_res = param_res.get("flip_depth")
            if isinstance(flip_res, dict):
                lines.append(
                    f"- **Recommended `FlipDepth`**: `{flip_res.get('value')}` (status: `{flip_res.get('status')}`, candidates: `{flip_res.get('candidates')}`)"
                )
            vpt_res = param_res.get("transpose_view_projection")
            if isinstance(vpt_res, dict) and vpt_res.get("value") is not None:
                lines.append(
                    f"- **Recommended `TransposeViewProjectionOnLoad`**: `{vpt_res.get('value')}` (status: `{vpt_res.get('status')}`, candidates: `{vpt_res.get('candidates')}`)"
                )
            previews = depth_ver.get("preview_artifacts") or []
            if previews:
                lines.extend([
                    "- **Visual `ReverseZ` verification rule**:",
                    "  - If `ReverseZ = true`: **near foreground objects must look BRIGHT** (closer to `1.0`) and **far sky/background DARK** (closer to `0.0`).",
                    "  - If `ReverseZ = false`: **near foreground objects must look DARK** (closer to `0.0`) and **far sky/background BRIGHT** (closer to `1.0`).",
                    "- **Sampled Depth EXR Previews** (left: raw `[0, 1]`; right: `[P1, P99]` contrast-stretched):",
                ])
                for art in previews:
                    rel = _rel_link(art.get("path", ""), markdown_dir)
                    lines.append(
                        f"  - Frame `{art.get('frame')}` (`min={art.get('min'):.6g}`, `max={art.get('max'):.6g}`): [{rel}]({rel})"
                    )

        # Jitter summary + post-unjitter residual stability
        jitter_info = seq_entry.get("jitter")
        jitter_ver = seq_entry.get("jitter_verification")
        if isinstance(jitter_info, dict) or isinstance(jitter_ver, dict):
            lines.extend(["", "### Jitter Sequence & Post-Unjitter Stability", ""])
            if isinstance(jitter_info, dict):
                rng = jitter_info.get("range_pixels") or {}
                lines.append(
                    f"- **Phase & bounds**: inferred phase `{jitter_info.get('phase_length')}`, "
                    f"unique phase samples `{jitter_info.get('unique_count')}`, "
                    f"pixel bounds X `{rng.get('min_x')}..{rng.get('max_x')}`, "
                    f"Y `{rng.get('min_y')}..{rng.get('max_y')}`"
                )
                if jitter_info.get("min_window_quadrants") is not None:
                    lines.append(
                        f"- **Sliding temporal window**: `{jitter_info.get('min_window_quadrants')}/4` quadrants "
                        f"over `{jitter_info.get('temporal_window_frames')}`-frame window "
                        f"(max centroid offset `{jitter_info.get('max_window_centroid_pixels')}` px)"
                    )
                if jitter_info.get("scatter_svg_path"):
                    rel_svg = _rel_link(jitter_info["scatter_svg_path"], markdown_dir)
                    lines.append(f"- **2D Jitter Scatter Plot**: [{rel_svg}]({rel_svg})")
            if isinstance(jitter_ver, dict):
                lines.append(
                    f"- **Authenticity**: declared `{jitter_ver.get('declared_state')}`, "
                    f"observed pixel state `{jitter_ver.get('observed_pixel_state')}` "
                    f"(raw median step `{jitter_ver.get('median_step_pixels')}` px, sign-flip rate `{jitter_ver.get('sign_flip_rate')}`)"
                )
                stability = jitter_ver.get("unjitter_stability")
                if isinstance(stability, dict):
                    lines.append(
                        f"- **Post-unjitter static-edge residual**: status `{stability.get('status')}`, "
                        f"documented `[1, 1]` step `{stability.get('documented_median_step_pixels')}` px, "
                        f"best candidate `{stability.get('best_scale')}` step `{stability.get('best_median_step_pixels')}` px"
                    )
            jit_res = param_res.get("jitter_scale")
            if isinstance(jit_res, dict):
                lines.append(
                    f"- **Recommended `JitterScale`**: `{jit_res.get('value')}` (status: `{jit_res.get('status')}`, candidates: `{jit_res.get('candidates')}`)"
                )

        # NSS offline diagnostics (exposure histograms & jitter videos)
        diag = seq_entry.get("nss_diagnostics")
        if isinstance(diag, dict):
            interp = diag.get("interpretation") or {}
            agg = diag.get("aggregate") or {}
            hist_interp = interp.get("histogram")
            jit_interp = interp.get("jitter")
            if isinstance(hist_interp, dict):
                lines.extend([
                    "",
                    "### Exposure & Tonemapped Luminance Diagnostics",
                    "",
                    f"- **Assessment**: `{hist_interp.get('assessment')}` — {hist_interp.get('meaning', hist_interp.get('summary', ''))}",
                ])
                hist_agg = agg.get("histogram")
                if isinstance(hist_agg, dict) and hist_agg.get("artifact"):
                    rel = _rel_link(hist_agg["artifact"], markdown_dir)
                    lines.append(f"  - **Aggregate Histogram**: [{rel}]({rel})")
                for f_item in diag.get("frames") or []:
                    if isinstance(f_item, dict) and isinstance(f_item.get("histogram"), dict):
                        art_p = f_item["histogram"].get("artifact")
                        if art_p:
                            rel = _rel_link(art_p, markdown_dir)
                            lines.append(f"  - Frame `{f_item.get('frame')}`: [{rel}]({rel})")
            if isinstance(jit_interp, dict):
                lines.extend([
                    "",
                    "### Offline Unjitter Comparison Videos",
                    "",
                    f"- **Assessment**: `{jit_interp.get('assessment')}` — {jit_interp.get('meaning', jit_interp.get('summary', ''))}",
                ])
                jit_agg = agg.get("jitter")
                for vid in (jit_agg.get("videos") if isinstance(jit_agg, dict) else None) or []:
                    if isinstance(vid, dict) and vid.get("artifact"):
                        rel = _rel_link(vid["artifact"], markdown_dir)
                        lines.append(f"  - **{vid.get('label', vid.get('variant_id', 'video'))}**: [{rel}]({rel})")

        # Optical flow pairing summary (concise warning frame list only)
        of_ver = seq_entry.get("optical_flow_verification")
        if isinstance(of_ver, dict) and of_ver.get("lanes"):
            lines.extend(["", "### Optical Flow Frame Pairing", ""])
            for lane in of_ver["lanes"]:
                warn_frames = lane.get("warning_frames") or []
                warn_str = ", ".join(str(f) for f in warn_frames) if warn_frames else "none"
                lines.append(
                    f"- **`{lane.get('name')}`**: `{lane.get('compared_frames', 0)}/{lane.get('frame_count', 0)}` frames compared; "
                    f"`PSNR(TP1/TM3) > PSNR(TP1/TM1)` warning frames (`{len(warn_frames)}`): `{warn_str}`"
                )

    lines.extend(["", "## Findings", "", *render_findings_markdown(payload.get("findings") or [])])
    return "\n".join(lines) + "\n"


def render_variant_plan_markdown(payload: dict[str, Any]) -> str:
    sample_upper = str(payload.get("sample") or "").upper()
    integration_label = f"{sample_upper} Integration Validation" if sample_upper else "Integration Validation"
    lines = [
        "# Replay Variant Plan",
        "",
        f"- **Overall Status**: `{payload.get('status')}` (`replayable={payload.get('replayable')}`)",
        f"- **Dataset Spec Check**: `{payload.get('spec_status', 'NOT_RUN')}`",
        f"- **{integration_label}**: `{payload.get('integration_status', 'NOT_RUN')}`",
        f"- **Dataset**: `{payload.get('dataset')}`",
        f"- **Technique / Sample**: `{payload.get('sample')}` (`{payload.get('profile')}`)",
        f"- **Scale**: `{payload.get('scale')}`",
        f"- **Source Reports**: `{len(payload.get('source_reports') or [])}`",
    ]
    sequences = (payload.get("replay_recommendation") or {}).get("sequences") or {}
    replayable_ranges = payload.get("replayable_ranges") or {}
    for seq_id, seq_plan in sequences.items():
        params = seq_plan.get("parameters") or {}
        variants = seq_plan.get("recommended_variants") or []
        rr = replayable_ranges.get(seq_id) if isinstance(replayable_ranges, dict) else None
        rr_suffix = ""
        if isinstance(rr, dict) and rr.get("replayable") and rr.get("truncated"):
            rr_suffix = f", prefix `{rr.get('contiguous_prefix_steps')}/{rr.get('declared_steps')}` steps (`{rr.get('first_frame')}..{rr.get('last_frame')}`)"
        lines.extend([
            "",
            f"## Sequence `{seq_id}` (`{len(variants)}` recommended variant(s){rr_suffix})",
            "",
            "| Parameter | Resolution State | Recommended Value | Candidates |",
            "|---|---|---|---|",
        ])
        for name, info in params.items():
            if not isinstance(info, dict):
                continue
            lines.append(
                f"| `{name}` | `{info.get('status')}` | `{info.get('value')}` | `{info.get('candidates')}` |"
            )
    return "\n".join(lines) + "\n"


def render_replay_markdown(manifest: dict[str, Any], *, markdown_dir: Path | None = None) -> str:
    variants = manifest.get("variants") or []
    dataset_cfg = manifest.get("dataset_config")
    ignored_cfg = manifest.get("ignored_dataset_config")
    lines = [
        "# Dataset Replay Summary",
        "",
        f"- **Status**: `{manifest.get('status')}`",
        f"- **Dataset**: `{manifest.get('dataset')}`",
        f"- **Sample**: `{manifest.get('sample')}` · **Sequence**: `{manifest.get('sequence')}` · **Scale**: `{manifest.get('scale')}`",
        f"- **Requested Steps**: `{manifest.get('requested_frames')}` · **Expected Saved Frames / Variant**: `{manifest.get('expected_saved_frames')}`",
        f"- **Dataset Declared `ReverseZ`**: `{manifest.get('dataset_reverse_z')}`",
    ]
    if dataset_cfg:
        lines.append(f"- **Dataset `config.json`**: `{dataset_cfg}`")
    elif ignored_cfg:
        lines.append(f"- **Dataset `config.json` (not merged)**: `{ignored_cfg}`")
    lines.extend([
        "",
        "## Variants",
        "",
        "| Variant ID | Status | Saved Frames | JitterScale | MVScale | ReverseZ | FlipDepth | MVJitterCancel | VPTranspose | Tonemap | Exposure |",
        "|---|---|---|---|---|---|---|---|---|---|---|",
    ])
    for variant in variants:
        params = variant.get("parameters") or {}
        lines.append(
            f"| `{variant.get('variant_id')}` | `{variant.get('status')}` | "
            f"`{variant.get('saved_frame_count')}/{variant.get('expected_saved_frames')}` | "
            f"`{params.get('jitter_scale')}` | `{params.get('motion_vector_scale')}` | "
            f"`{params.get('reverse_z')}` | `{params.get('flip_depth')}` | "
            f"`{params.get('motion_vectors_jitter_cancellation')}` | "
            f"`{params.get('transpose_view_projection')}` | `{params.get('tonemap')}` | "
            f"`{params.get('exposure')}` |"
        )
    failures = [v for v in variants if v.get("failure_reasons")]
    if failures:
        lines.extend(["", "## Failure Reasons", ""])
        for variant in failures:
            for reason in variant.get("failure_reasons") or []:
                lines.append(f"- **`{variant.get('variant_id')}`**: {reason}")
    return "\n".join(lines) + "\n"


def render_video_markdown(manifest: dict[str, Any], *, markdown_dir: Path | None = None) -> str:
    videos = manifest.get("videos") or []
    lines = [
        "# Video Generation Summary",
        "",
        f"- **Status**: `{manifest.get('status')}`",
        f"- **Output Directory**: `{manifest.get('output_dir')}`",
        f"- **FPS**: `{manifest.get('fps')}` · **Tonemap**: `{manifest.get('tonemap')}` · **Exposure**: `{manifest.get('exposure')}`",
    ]
    if manifest.get("comparison_video"):
        comp = manifest["comparison_video"]
        rel_comp = _rel_link(comp.get("output_path", ""), markdown_dir)
        lines.append(
            f"- **Comparison Grid**: [{rel_comp}]({rel_comp}) (`{comp.get('width')}x{comp.get('height')}`, `{comp.get('frame_count')}` frames)"
        )
    if manifest.get("skipped_variants"):
        lines.append(f"- **Skipped Variants**: `{manifest.get('skipped_variants')}`")
    lines.extend([
        "",
        "## Encoded Videos",
        "",
        "| Variant / Name | Resolution | Frames | FPS | Tonemap | Path |",
        "|---|---|---|---|---|---|",
    ])
    for video in videos:
        rel = _rel_link(video.get("output_path", ""), markdown_dir)
        lines.append(
            f"| `{video.get('variant_id')}` | `{video.get('width')}x{video.get('height')}` | "
            f"`{video.get('frame_count')}` | `{video.get('fps')}` | `{video.get('tonemap')}` | [{rel}]({rel}) |"
        )
    return "\n".join(lines) + "\n"


def render_batch_markdown(
    title: str,
    skill: str,
    items: Sequence[dict[str, Any]],
    *,
    markdown_dir: Path | None = None,
) -> str:
    lines = [
        f"# {title}",
        "",
        f"- **Workflow**: `{skill}`",
        f"- **Datasets / Runs**: `{len(items)}`",
        "",
        "| Dataset | Sequence | Profile / Sample | Status | Errors | Warnings | Report |",
        "|---|---|---|---|---|---|---|",
    ]
    for item in items:
        rel = _rel_link(item.get("report_path", ""), markdown_dir) if item.get("report_path") else "N/A"
        link = f"[{rel}]({rel})" if item.get("report_path") else "N/A"
        lines.append(
            f"| `{item.get('name')}` | `{item.get('sequence', '0000')}` | `{item.get('profile_or_sample', '')}` | "
            f"`{item.get('status')}` | `{item.get('errors', 0)}` | `{item.get('warnings', 0)}` | {link} |"
        )
    return "\n".join(lines) + "\n"
