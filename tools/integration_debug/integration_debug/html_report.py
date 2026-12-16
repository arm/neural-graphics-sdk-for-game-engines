# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

from copy import deepcopy
from functools import partial
import html
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
from ipaddress import IPv4Address
import json
import math
import os
from pathlib import Path
import re
import sys
import tempfile
from typing import Any
from urllib.parse import parse_qs, quote, unquote, urlsplit
import webbrowser

_TOOLS_DIR = Path(__file__).resolve().parents[2]
if str(_TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(_TOOLS_DIR))
from common import (  # noqa: E402
    count_grouped_findings,
    evaluate_integration_report_status,
    is_spec_check_finding,
)


SCHEMA_VERSION = 1
MAX_LOG_TAIL_BYTES = 32 * 1024
MAX_UPLOAD_BYTES = 256 * 1024 * 1024
MAX_IMAGE_PIXELS = 64 * 1024 * 1024
DEFAULT_SERVER_PORT = 8765
MIN_TCP_PORT = 1
MAX_TCP_PORT = 65535
DEFAULT_HTTP_PORT = 80
EXR_MAGIC = b"\x76\x2f\x31\x01"
PNG_MIN_HEADER_BYTES = 25
PNG_BIT_DEPTH_OFFSET = 24
PNG_16BIT_DEPTH = 16
HEADER_LEN_BYTES = 4
FLOAT32_RGB_STRIDE = 12
STREAM_CHUNK_BYTES = 64 * 1024
SAFE_FILENAME_RE = re.compile(r"^[A-Za-z0-9._-]+$")


class HtmlReportError(RuntimeError):
    pass


def _read_json_file(path: Path) -> dict[str, Any] | None:
    if not path.is_file() or path.is_symlink():
        return None
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise HtmlReportError(f"Invalid JSON in {path}: {error}") from error
    if not isinstance(data, dict):
        raise HtmlReportError(f"Expected JSON object in {path}")
    return data


def _read_text_tail(path: Path, max_bytes: int = MAX_LOG_TAIL_BYTES) -> str | None:
    if max_bytes <= 0 or not path.is_file() or path.is_symlink():
        return None
    try:
        with path.open("rb") as handle:
            handle.seek(0, os.SEEK_END)
            file_size = handle.tell()
            truncated = file_size > max_bytes
            if truncated:
                handle.seek(file_size - max_bytes, os.SEEK_SET)
            else:
                handle.seek(0, os.SEEK_SET)
            raw = handle.read(max_bytes)
    except OSError:
        return None
    if truncated:
        raw = b"... [truncated earlier log output] ...\n" + raw
    return raw.decode("utf-8", errors="replace")


def _safe_within(child: Path, parent: Path) -> bool:
    try:
        resolved_child = child.resolve()
        resolved_parent = parent.resolve()
    except OSError:
        return False
    return resolved_child == resolved_parent or resolved_parent in resolved_child.parents


def _has_symlink_component(candidate: Path, root: Path) -> bool:
    if candidate.is_symlink():
        return True
    try:
        resolved_root = root.resolve()
    except OSError:
        return True
    current = candidate
    while current != current.parent:
        if current.is_symlink():
            return True
        try:
            if current.resolve() == resolved_root:
                break
        except OSError:
            return True
        current = current.parent
    return False


def _is_valid_workspace_file(path: Path, root: Path) -> bool:
    return (
        not _has_symlink_component(path, root)
        and _safe_within(path, root)
        and path.is_file()
    )


_ALLOWED_EVIDENCE_IMAGE_SUFFIXES = (".png", ".jpg", ".jpeg", ".webp", ".svg")
_URI_SCHEME_RE = re.compile(r"^[a-zA-Z][a-zA-Z0-9+.-]*:")


def _sanitize_evidence_image_ref(
    raw_ref: Any,
    workspace_root: Path,
    rel_base: Path,
) -> str | None:
    if not isinstance(raw_ref, str):
        return None
    ref_str = raw_ref.strip()
    if not ref_str or _URI_SCHEME_RE.match(ref_str) or ref_str.startswith(("/", "\\")):
        return None
    candidate = Path(ref_str)
    if candidate.is_absolute() or ".." in candidate.parts:
        return None
    if candidate.suffix.lower() not in _ALLOWED_EVIDENCE_IMAGE_SUFFIXES:
        return None
    img_path = workspace_root / candidate
    if not _is_valid_workspace_file(img_path, workspace_root):
        return None
    rel_posix = _rel_posix(img_path, rel_base)
    if _URI_SCHEME_RE.match(rel_posix):
        return None
    return "/".join(quote(part, safe="-._~") for part in rel_posix.split("/"))


def _read_workspace_json(path: Path, root: Path) -> dict[str, Any] | None:
    if not _is_valid_workspace_file(path, root):
        return None
    return _read_json_file(path)


def _select_workspace_json(primary: Path, fallback: Path, root: Path) -> Path:
    if _is_valid_workspace_file(primary, root):
        return primary
    if _is_valid_workspace_file(fallback, root):
        return fallback
    return primary


def _rel_posix(target: Path, base_dir: Path) -> str:
    return Path(os.path.relpath(target.resolve(), base_dir.resolve())).as_posix()


def _natural_frame_sort_key(name: str) -> tuple[int, int | str, str]:
    stem = Path(name).stem
    if stem.isdigit():
        return (0, int(stem), name)
    return (1, stem, name)


def _list_exr_frames(exr_dir: Path, workspace_root: Path) -> list[str]:
    if not exr_dir.is_dir() or _has_symlink_component(exr_dir, workspace_root):
        return []
    if not _safe_within(exr_dir, workspace_root):
        return []
    frames = [
        entry.name
        for entry in exr_dir.iterdir()
        if entry.is_file() and not entry.is_symlink() and entry.suffix.lower() == ".exr"
    ]
    frames.sort(key=_natural_frame_sort_key)
    return frames


def _resolve_variant_artifact(
    results_dir: Path,
    workspace_root: Path,
    raw_path: str | None,
) -> Path | None:
    if not raw_path:
        return None
    candidate = Path(raw_path)
    if not candidate.is_absolute():
        candidate = results_dir / candidate
    if _has_symlink_component(candidate, workspace_root) or not _safe_within(candidate, workspace_root):
        return None
    return candidate


def _matches_replay_validation_scope(
    pre_validation: dict[str, Any],
    replay_manifest: dict[str, Any],
) -> bool:
    if not isinstance(pre_validation.get("sequences"), list):
        return False
    manifest_dataset = replay_manifest.get("dataset")
    if isinstance(manifest_dataset, str) and manifest_dataset:
        if pre_validation.get("dataset") != manifest_dataset:
            return False
    manifest_scale = replay_manifest.get("scale")
    report_scale = pre_validation.get("scale")
    if isinstance(manifest_scale, str) and isinstance(report_scale, str):
        if manifest_scale != report_scale:
            return False
    sample = replay_manifest.get("sample")
    profile = pre_validation.get("profile")
    if sample in ("nss", "nfru") and isinstance(profile, str) and profile:
        if not profile.startswith(f"{sample}-"):
            return False
    return True


def _load_sequence_frame_exposures(
    dataset_path: str | None,
    sequence: str,
    sample: str | None,
    fallback_exposure: float,
) -> dict[int, float]:
    if not dataset_path or not isinstance(sequence, str) or not sequence.isdigit():
        return {}
    seq_file = Path(dataset_path).expanduser().resolve() / f"{sequence}.json"
    if not seq_file.is_file() or seq_file.is_symlink():
        return {}
    try:
        metadata = json.loads(seq_file.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError):
        return {}
    frames = metadata.get("Frames") if isinstance(metadata, dict) else None
    if not isinstance(frames, list):
        return {}
    values: dict[int, float] = {}
    for position, frame in enumerate(frames):
        if not isinstance(frame, dict):
            continue
        index = frame.get("Frame", frame.get("FrameNumber", position))
        if not isinstance(index, int) or isinstance(index, bool) or index < 0 or index in values:
            continue
        raw = frame.get("Exposure", 1.0)
        if not isinstance(raw, (int, float)) or isinstance(raw, bool):
            continue
        try:
            numeric_exposure = float(raw)
        except OverflowError:
            continue
        if not math.isfinite(numeric_exposure):
            continue
        if numeric_exposure > 0.0:
            values[index] = numeric_exposure
        elif sample == "nfru":
            values[index] = fallback_exposure
    if len(set(values.values())) <= 1:
        return {}
    if sample == "nfru":
        return {index - 1: value for index, value in values.items() if index > 0}
    return values


def _sanitize_pre_validation_diagnostics(
    pre_validation: dict[str, Any] | None,
    workspace_root: Path,
    rel_base: Path,
) -> dict[str, Any] | None:
    if not isinstance(pre_validation, dict):
        return pre_validation
    sequences = pre_validation.get("sequences")
    if not isinstance(sequences, list) or not any(
        isinstance(seq, dict)
        and (
            isinstance(seq.get("nss_diagnostics"), dict)
            or isinstance((seq.get("depth_verification") or {}).get("preview_artifacts"), list)
        )
        for seq in sequences
    ):
        return pre_validation

    sanitized = deepcopy(pre_validation)

    def _clean_media_rel(raw: Any, allowed_suffixes: tuple[str, ...] = (".png", ".mp4")) -> str | None:
        if not isinstance(raw, str) or not raw:
            return None
        raw_path = Path(raw)
        candidates = (
            [raw_path]
            if raw_path.is_absolute()
            else [
                workspace_root / raw_path,
                workspace_root / "reports" / raw_path,
                *(
                    workspace_root / skill_dir / raw_path
                    for skill_dir in (
                        "depth-analysis",
                        "jitter-analysis",
                        "exposure-analysis",
                        "motion-analysis",
                        "optical-flow-analysis",
                        "dataset-spec-check",
                    )
                ),
            ]
        )
        for candidate in candidates:
            if candidate.suffix.lower() not in allowed_suffixes:
                continue
            if _is_valid_workspace_file(candidate, workspace_root):
                return _encode_rel_url_path(_rel_posix(candidate, rel_base))
        return None

    for seq in sanitized.get("sequences", []):
        if not isinstance(seq, dict):
            continue
        dv = seq.get("depth_verification")
        if isinstance(dv, dict) and isinstance(dv.get("preview_artifacts"), list):
            cleaned_previews = []
            for item in dv["preview_artifacts"]:
                if not isinstance(item, dict):
                    continue
                cleaned_p = _clean_media_rel(item.get("path"), (".png",))
                if cleaned_p is not None:
                    cleaned_previews.append({**item, "path": cleaned_p})
            dv["preview_artifacts"] = cleaned_previews
        diag = seq.get("nss_diagnostics")
        if not isinstance(diag, dict):
            continue
        raw_artifacts = diag.get("artifacts")
        if isinstance(raw_artifacts, list):
            cleaned_list = [
                cleaned
                for item in raw_artifacts
                if (cleaned := _clean_media_rel(item)) is not None
            ]
            diag["artifacts"] = cleaned_list
        agg = diag.get("aggregate")
        if isinstance(agg, dict):
            hist_agg = agg.get("histogram")
            if isinstance(hist_agg, dict) and "artifact" in hist_agg:
                hist_agg["artifact"] = _clean_media_rel(hist_agg.get("artifact"), (".png",))
            jit_agg = agg.get("jitter")
            if isinstance(jit_agg, dict) and isinstance(jit_agg.get("videos"), list):
                cleaned_videos = []
                for vid_item in jit_agg["videos"]:
                    if not isinstance(vid_item, dict):
                        continue
                    cleaned_mp4 = _clean_media_rel(vid_item.get("artifact"), (".mp4",))
                    if cleaned_mp4 is not None:
                        cleaned_videos.append({**vid_item, "artifact": cleaned_mp4})
                jit_agg["videos"] = cleaned_videos
        frames = diag.get("frames")
        if isinstance(frames, list):
            for frame_item in frames:
                if not isinstance(frame_item, dict):
                    continue
                for section_key in ("jitter", "histogram"):
                    sec = frame_item.get(section_key)
                    if isinstance(sec, dict) and "artifact" in sec:
                        sec["artifact"] = _clean_media_rel(sec.get("artifact"), (".png",))
    return sanitized


def _merge_nss_diagnostics(
    existing: dict[str, Any] | None,
    incoming: dict[str, Any] | None,
) -> dict[str, Any] | None:
    if not isinstance(incoming, dict):
        return existing
    if not isinstance(existing, dict):
        return deepcopy(incoming)
    if existing.get("status") == "blocked" and incoming.get("status") == "generated":
        return deepcopy(incoming)
    merged = deepcopy(existing)
    for key in ("histogram", "jitter"):
        inc_agg = (incoming.get("aggregate") or {}).get(key)
        if inc_agg is not None:
            merged.setdefault("aggregate", {})[key] = deepcopy(inc_agg)
        inc_interp = (incoming.get("interpretation") or {}).get(key)
        if inc_interp is not None:
            merged.setdefault("interpretation", {})[key] = deepcopy(inc_interp)
    existing_frames = {
        int(f["frame"]): deepcopy(f)
        for f in (merged.get("frames") or [])
        if isinstance(f, dict) and isinstance(f.get("frame"), int)
    }
    for f in incoming.get("frames") or []:
        if not isinstance(f, dict) or not isinstance(f.get("frame"), int):
            continue
        fid = int(f["frame"])
        target = existing_frames.setdefault(fid, {"frame": fid})
        for k, v in f.items():
            if k != "frame":
                target[k] = deepcopy(v)
    merged["frames"] = [existing_frames[k] for k in sorted(existing_frames)]
    art_list = list(merged.get("artifacts") or [])
    for item in incoming.get("artifacts") or []:
        if item not in art_list:
            art_list.append(item)
    merged["artifacts"] = art_list
    warn_list = list(merged.get("warnings") or [])
    for w in incoming.get("warnings") or []:
        if w not in warn_list:
            warn_list.append(w)
    merged["warnings"] = warn_list
    sel_diags: list[str] = []
    for diag_name in ("jitter", "histogram"):
        if diag_name in (merged.get("selected_diagnostics") or []) or diag_name in (
            incoming.get("selected_diagnostics") or []
        ):
            sel_diags.append(diag_name)
    if sel_diags:
        merged["selected_diagnostics"] = sel_diags
    if incoming.get("window_mode") == "aligned_subset":
        merged["window_mode"] = "aligned_subset"
    sel = sorted({*(merged.get("selected_frames") or []), *(incoming.get("selected_frames") or [])})
    merged["selected_frames"] = sel
    old_wc = ((merged.get("summary") or {}).get("warning_counts")) or {}
    inc_wc = ((incoming.get("summary") or {}).get("warning_counts")) or {}
    preflight_warn = max(int(old_wc.get("preflight", 0)), int(inc_wc.get("preflight", 0)))
    total_warn = preflight_warn + len(warn_list)
    summary_obj = merged.setdefault("summary", {})
    summary_obj["frames"] = len(sel)
    summary_obj["artifacts"] = len(art_list)
    summary_obj["warnings"] = total_warn
    summary_obj["warning_counts"] = {
        "preflight": preflight_warn,
        "diagnostic": len(warn_list),
        "total": total_warn,
    }
    win_mode = merged.get("window_mode", "full_timeline")
    if win_mode == "aligned_subset":
        overall_assessment = "aligned_subset_diagnostics_generated"
        overall_meaning = (
            f"Visual diagnostics were generated on an in-memory aligned subset of "
            f"{len(sel)} frame(s) ({sel[0]}..{sel[-1]}) because the full dataset had frame-alignment errors."
            if sel
            else "Visual diagnostics were generated on an in-memory aligned subset."
        )
    elif total_warn > 0:
        overall_assessment = "diagnostics_generated_with_warnings"
        overall_meaning = (
            "Diagnostics were generated, and one or more preflight or heuristic warnings require follow-up."
        )
    else:
        overall_assessment = "diagnostics_generated_without_warnings"
        overall_meaning = (
            "Diagnostics were generated without triggering configured heuristic warnings. "
            "This does not prove that integration behavior or final image quality is correct."
        )
    merged.setdefault("interpretation", {})["overall"] = {
        "assessment": overall_assessment,
        "meaning": overall_meaning,
        "next_step": "Inspect the exposure histogram and jitter comparison videos in index.html.",
    }
    return merged


def _is_spec_check_finding_id(check_id: str) -> bool:
    return is_spec_check_finding(check_id)


_SKILL_REPORT_SUBDIRS: dict[str, str] = {
    "spec-check.json": "dataset-spec-check",
    "motion-analysis.json": "motion-analysis",
    "depth-analysis.json": "depth-analysis",
    "jitter-analysis.json": "jitter-analysis",
    "exposure-analysis.json": "exposure-analysis",
    "optical-flow-analysis.json": "optical-flow-analysis",
    "variant-plan.json": "plan-variants",
}


def _find_modular_json(workspace_root: Path, filename: str) -> Path:
    candidates = [workspace_root / "reports" / filename]
    skill_dir = _SKILL_REPORT_SUBDIRS.get(filename)
    if skill_dir:
        candidates.append(workspace_root / skill_dir / filename)
    candidates.append(workspace_root / filename)
    for cand in candidates:
        if _is_valid_workspace_file(cand, workspace_root):
            return cand
    return candidates[0]


def _assemble_modular_pre_validation(workspace_root: Path) -> dict[str, Any] | None:
    modular_names = (
        "spec-check.json",
        "motion-analysis.json",
        "depth-analysis.json",
        "jitter-analysis.json",
        "exposure-analysis.json",
        "optical-flow-analysis.json",
    )
    loaded: list[tuple[str, dict[str, Any]]] = []
    for name in modular_names:
        cand = _find_modular_json(workspace_root, name)
        payload = _read_workspace_json(cand, workspace_root)
        if isinstance(payload, dict) and payload.get("status") != "NOT_APPLICABLE":
            loaded.append((name, payload))
    if not loaded:
        return None

    variant_plan = _read_workspace_json(_find_modular_json(workspace_root, "variant-plan.json"), workspace_root)
    base = deepcopy(loaded[0][1])
    seq_map: dict[str, dict[str, Any]] = {}
    seq_order: list[str] = []
    seen_findings: set[str] = set()
    merged_findings: list[dict[str, Any]] = []
    total_files_scanned = 0
    complete_scan = True
    replayable = True

    for name, payload in loaded:
        if payload.get("complete_scan") is False:
            complete_scan = False
        if payload.get("replayable") is False:
            replayable = False
        summary_files = int(((payload.get("summary") or {}).get("files_scanned")) or 0)
        if name == "spec-check.json":
            total_files_scanned = summary_files
        elif total_files_scanned == 0:
            total_files_scanned += summary_files

        for finding in payload.get("findings") or []:
            if not isinstance(finding, dict):
                continue
            fkey = json.dumps(finding, sort_keys=True, default=str)
            if fkey not in seen_findings:
                seen_findings.add(fkey)
                merged_findings.append(deepcopy(finding))

        for seq_entry in payload.get("sequences") or []:
            if not isinstance(seq_entry, dict) or not isinstance(seq_entry.get("sequence"), str):
                continue
            sid = seq_entry["sequence"]
            if sid not in seq_map:
                seq_map[sid] = deepcopy(seq_entry)
                seq_order.append(sid)
                continue
            target = seq_map[sid]
            if name == "spec-check.json" and seq_entry.get("lanes"):
                target["lanes"] = deepcopy(seq_entry["lanes"])
            if seq_entry.get("replayable_range") is not None and (
                name == "spec-check.json" or target.get("replayable_range") is None
            ):
                target["replayable_range"] = deepcopy(seq_entry["replayable_range"])
            for field_name in (
                "motion_precision",
                "jitter_verification",
                "depth_verification",
                "optical_flow_verification",
                "viewproj_jitter_verification",
            ):
                if seq_entry.get(field_name) is not None:
                    target[field_name] = deepcopy(seq_entry[field_name])
            if isinstance(seq_entry.get("jitter"), dict) and (
                "phase_length" in seq_entry["jitter"] or target.get("jitter") is None
            ):
                target["jitter"] = deepcopy(seq_entry["jitter"])
            if isinstance(seq_entry.get("exposure"), dict):
                target["exposure"] = deepcopy(seq_entry["exposure"])
            if isinstance(seq_entry.get("parameter_resolution"), dict):
                target_pr = target.setdefault("parameter_resolution", {})
                for pk, pv in seq_entry["parameter_resolution"].items():
                    target_pr[pk] = deepcopy(pv)
            if isinstance(seq_entry.get("nss_diagnostics"), dict):
                target["nss_diagnostics"] = _merge_nss_diagnostics(
                    target.get("nss_diagnostics"),
                    seq_entry["nss_diagnostics"],
                )

    if isinstance(variant_plan, dict) and isinstance(variant_plan.get("replay_recommendation"), dict):
        base["replay_recommendation"] = deepcopy(variant_plan["replay_recommendation"])
        for sid, rec in (variant_plan["replay_recommendation"].get("sequences") or {}).items():
            if sid in seq_map and isinstance(rec, dict) and isinstance(rec.get("parameters"), dict):
                target_pr = seq_map[sid].setdefault("parameter_resolution", {})
                for pk, pv in rec["parameters"].items():
                    if not isinstance(pv, dict):
                        continue
                    existing_pr = target_pr.get(pk)
                    if (
                        pk not in target_pr
                        or pv.get("resolved_by") == "visual_qa"
                        or (
                            pv.get("status") == "confirmed"
                            and isinstance(existing_pr, dict)
                            and existing_pr.get("status") != "confirmed"
                        )
                    ):
                        target_pr[pk] = deepcopy(pv)

    spec_loaded = next((p for n, p in loaded if n == "spec-check.json"), None)
    integration_loaded = [(n, p) for n, p in loaded if n != "spec-check.json"]
    if spec_loaded is not None:
        spec_findings = [f for f in (spec_loaded.get("findings") or []) if isinstance(f, dict)]
        spec_errors, spec_warnings, _ = count_grouped_findings(spec_findings)
        spec_failed = (
            spec_loaded.get("status") in ("FAIL", "FATAL")
            or spec_loaded.get("replayable") is False
            or spec_loaded.get("complete_scan") is False
        )
        spec_check_summary: dict[str, Any] = {
            "status": "FAIL" if spec_failed else "PASS",
            "errors": spec_errors,
            "warnings": spec_warnings,
            "files_scanned": int(((spec_loaded.get("summary") or {}).get("files_scanned")) or 0),
        }
        replayable = (
            spec_loaded.get("replayable") is not False
            and spec_loaded.get("complete_scan") is not False
            and complete_scan
        )
    else:
        spec_check_summary = {"status": "NOT_RUN", "errors": 0, "warnings": 0, "files_scanned": 0}
        replayable = replayable and complete_scan

    if integration_loaded:
        seen_int_findings: set[str] = set()
        int_findings: list[dict[str, Any]] = []
        exclude_spec = spec_loaded is not None
        int_failed = False
        for _, int_payload in integration_loaded:
            if evaluate_integration_report_status(int_payload, exclude_spec_check=exclude_spec) == "FAIL":
                int_failed = True
            for finding in int_payload.get("findings") or []:
                if not isinstance(finding, dict):
                    continue
                if exclude_spec and is_spec_check_finding(finding.get("check_id")):
                    continue
                fkey = json.dumps(finding, sort_keys=True, default=str)
                if fkey in seen_int_findings:
                    continue
                seen_int_findings.add(fkey)
                int_findings.append(finding)
        int_errors, int_warnings, _ = count_grouped_findings(int_findings)
        rec_seqs = ((base.get("replay_recommendation") or {}).get("sequences")) or {}
        first_sid = seq_order[0] if seq_order else "0000"
        cand_variants = len(((rec_seqs.get(first_sid) or {}).get("recommended_variants")) or [])
        integration_validation_summary: dict[str, Any] = {
            "status": "FAIL" if (int_failed or int_errors > 0) else "PASS",
            "errors": int_errors,
            "warnings": int_warnings,
            "checks_run": [n.replace(".json", "") for n, _ in integration_loaded],
            "candidate_variants": cand_variants,
        }
    else:
        integration_validation_summary = {
            "status": "NOT_RUN",
            "errors": 0,
            "warnings": 0,
            "checks_run": [],
            "candidate_variants": 0,
        }

    overall = (
        "FAIL"
        if (
            not replayable
            or spec_check_summary["status"] == "FAIL"
            or integration_validation_summary["status"] == "FAIL"
        )
        else "PASS"
    )

    err_count, warn_count, info_count = count_grouped_findings(merged_findings)

    blocking_findings: list[dict[str, Any]] = []
    if not replayable:
        raw_blocking = (
            (variant_plan.get("blocking_findings") if isinstance(variant_plan, dict) else None)
            or (spec_loaded.get("blocking_findings") if isinstance(spec_loaded, dict) else None)
            or []
        )
        blocking_findings = [dict(item) for item in raw_blocking if isinstance(item, dict)]

    base.update({
        "complete_scan": complete_scan,
        "replayable": replayable,
        "blocking_findings": blocking_findings,
        "status": overall,
        "spec_check_summary": spec_check_summary,
        "integration_validation_summary": integration_validation_summary,
        "sequences": [seq_map[sid] for sid in seq_order],
        "findings": merged_findings,
        "summary": {
            "sequences": len(seq_order),
            "files_scanned": total_files_scanned,
            "findings": {
                "errors": err_count,
                "warnings": warn_count,
                "info": info_count,
            },
        },
    })
    return base


_VQA_CONFIG_KEY_TO_PARAM: dict[str, str] = {
    "ReverseZ": "reverse_z",
    "FlipDepth": "flip_depth",
    "MotionVectorScale": "motion_vector_scale",
    "JitterScale": "jitter_scale",
    "MotionVectorsJitterCancellation": "motion_vectors_jitter_cancellation",
    "TransposeViewProjectionOnLoad": "transpose_view_projection",
    "Tonemap": "tonemap",
}


def _swept_parameter_keys(replay_manifest: dict[str, Any] | None) -> set[str]:
    if not isinstance(replay_manifest, dict):
        return set()
    variants = replay_manifest.get("variants")
    if not isinstance(variants, list) or len(variants) < 2:
        return set()
    swept: set[str] = set()
    for param_key in _VQA_CONFIG_KEY_TO_PARAM.values():
        distinct = {
            json.dumps((v.get("parameters") or {}).get(param_key), sort_keys=True)
            for v in variants
            if isinstance(v, dict)
        }
        if len(distinct) > 1:
            swept.add(param_key)
    return swept


_INTERNAL_VQA_CODE_TOKEN = r"(?:(?:VQA|QA|PAT)-(?:[A-Z0-9]+-)?\d+|L[123]-\d+|NON-\d+)"
_INTERNAL_VQA_PAREN_RE = re.compile(
    rf"\s*\(\s*{_INTERNAL_VQA_CODE_TOKEN}(?:\s*[,/;+&]\s*{_INTERNAL_VQA_CODE_TOKEN})*\s*\)"
)
_INTERNAL_VQA_LEADING_RE = re.compile(
    rf"^\s*{_INTERNAL_VQA_CODE_TOKEN}(?:\s*[,/;+&]\s*{_INTERNAL_VQA_CODE_TOKEN})*\s*[:\-–—]\s*"
)
_INTERNAL_VQA_BARE_RE = re.compile(rf"\b{_INTERNAL_VQA_CODE_TOKEN}\b")


def _strip_internal_vqa_codes(text: str) -> str:
    cleaned = _INTERNAL_VQA_PAREN_RE.sub("", text)
    cleaned = _INTERNAL_VQA_LEADING_RE.sub("", cleaned)
    cleaned = _INTERNAL_VQA_BARE_RE.sub("", cleaned)
    cleaned = re.sub(r"\s+([,.;:!?])", r"\1", cleaned)
    cleaned = re.sub(r"\(\s*[,;/&\-\s]*\)", "", cleaned)
    cleaned = re.sub(r"[ \t]{2,}", " ", cleaned)
    return cleaned.strip()


def _sanitize_visual_qa_payload(visual_qa: dict[str, Any]) -> dict[str, Any]:
    """Strip internal QA/catalog reference codes (VQA-*, L1-*, QA-*, PAT-*, NON-*) from user-facing text."""
    sanitized = deepcopy(visual_qa)
    if isinstance(sanitized.get("summary"), str):
        sanitized["summary"] = _strip_internal_vqa_codes(sanitized["summary"])
    rec = sanitized.get("narrowed_config_recommendation")
    if isinstance(rec, dict):
        for key in ("summary", "rationale"):
            if isinstance(rec.get(key), str):
                rec[key] = _strip_internal_vqa_codes(rec[key])
        if isinstance(rec.get("rationale_items"), list):
            for item in rec["rationale_items"]:
                if isinstance(item, dict) and isinstance(item.get("reason"), str):
                    item["reason"] = _strip_internal_vqa_codes(item["reason"])
    for finding in sanitized.get("verified_findings") or []:
        if not isinstance(finding, dict):
            continue
        finding.pop("id", None)
        for key in ("title", "root_cause", "recommendation"):
            if isinstance(finding.get(key), str):
                finding[key] = _strip_internal_vqa_codes(finding[key])
        if isinstance(finding.get("evidence_metrics"), list):
            finding["evidence_metrics"] = [
                _strip_internal_vqa_codes(m) if isinstance(m, str) else m
                for m in finding["evidence_metrics"]
            ]
    for item in sanitized.get("resolved_checks") or []:
        if isinstance(item, dict) and isinstance(item.get("resolution"), str):
            item["resolution"] = _strip_internal_vqa_codes(item["resolution"])
    for item in sanitized.get("rejected_or_downgraded") or []:
        if isinstance(item, dict):
            for key in ("original_claim", "counter_evidence"):
                if isinstance(item.get(key), str):
                    item[key] = _strip_internal_vqa_codes(item[key])
    return sanitized


def _apply_visual_qa_resolutions_to_pre_validation(
    pre_validation: dict[str, Any] | None,
    visual_qa: dict[str, Any] | None,
    *,
    replay_manifest: dict[str, Any] | None = None,
) -> dict[str, Any] | None:
    if not isinstance(pre_validation, dict) or not isinstance(visual_qa, dict):
        return pre_validation
    rec = visual_qa.get("narrowed_config_recommendation")
    stages_reviewed = [str(s).lower() for s in (visual_qa.get("stages_reviewed") or [])]
    has_stage_b = "replay" in stages_reviewed
    raw_locked = (
        rec.get("stage_a_locked_overrides")
        if has_stage_b and isinstance(rec, dict) and isinstance(rec.get("stage_a_locked_overrides"), dict)
        else (rec.get("locked_overrides") if isinstance(rec, dict) else None)
    )
    swept_keys = _swept_parameter_keys(replay_manifest) if has_stage_b else set()
    # Keep Dataset Validation scoped to pre-replay (Stage A) conclusions: never overwrite
    # parameters that were swept during Stage 3 replay or left unresolved in variant-plan.json.
    locked: dict[str, Any] | None = None
    if isinstance(raw_locked, dict):
        if has_stage_b and not (isinstance(rec, dict) and isinstance(rec.get("stage_a_locked_overrides"), dict)):
            rec_seqs_existing = ((pre_validation.get("replay_recommendation") or {}).get("sequences")) or {}
            first_existing_params = (
                next(iter(rec_seqs_existing.values())).get("parameters")
                if rec_seqs_existing and isinstance(next(iter(rec_seqs_existing.values())), dict)
                else {}
            )
            has_stage_a_plan = isinstance(first_existing_params, dict) and any(
                isinstance(p, dict) and p.get("resolved_by") == "visual_qa"
                for p in first_existing_params.values()
            )
            filtered: dict[str, Any] = {}
            for cfg_key, val in raw_locked.items():
                pkey = _VQA_CONFIG_KEY_TO_PARAM.get(cfg_key)
                if pkey in swept_keys:
                    continue
                if has_stage_a_plan and pkey and isinstance(first_existing_params.get(pkey), dict):
                    if first_existing_params[pkey].get("status") != "confirmed":
                        continue
                filtered[cfg_key] = val
            locked = filtered
        else:
            locked = dict(raw_locked)
    resolved_checks = visual_qa.get("resolved_checks")
    if not isinstance(locked, dict) and not isinstance(resolved_checks, list):
        return pre_validation

    updated = deepcopy(pre_validation)
    rationale_by_param: dict[str, str] = {}
    if isinstance(rec, dict) and isinstance(rec.get("rationale_items"), list):
        for item in rec["rationale_items"]:
            if isinstance(item, dict) and isinstance(item.get("parameter"), str):
                rationale_by_param[item["parameter"]] = str(item.get("reason") or "").strip()

    resolved_check_map: dict[str, str] = {}
    if isinstance(resolved_checks, list):
        for item in resolved_checks:
            if isinstance(item, dict) and isinstance(item.get("check_id"), str):
                resolved_check_map[item["check_id"]] = str(item.get("resolution") or "Resolved by Visual QA").strip()

    is_nfru_profile = str(updated.get("profile") or "").startswith("nfru") or str(updated.get("sample") or "").lower() == "nfru"
    nfru_only_keys = {"tonemap", "transpose_view_projection"}

    def _update_param_dict(params: dict[str, Any]) -> None:
        if not isinstance(locked, dict):
            return
        for cfg_key, val in locked.items():
            if val is None:
                continue
            param_key = _VQA_CONFIG_KEY_TO_PARAM.get(cfg_key)
            if not param_key:
                continue
            if param_key in nfru_only_keys and not is_nfru_profile:
                continue
            existing = params.get(param_key) if isinstance(params.get(param_key), dict) else {}
            if existing.get("status") == "confirmed" and existing.get("value") == val:
                continue
            reason = rationale_by_param.get(cfg_key) or f"Confirmed by Visual QA ({cfg_key}={val})."
            new_entry = {
                **existing,
                "status": "confirmed",
                "value": val,
                "candidates": [val],
                "reason": f"Confirmed by Visual QA: {reason}",
                "resolved_by": "visual_qa",
            }
            if param_key in ("motion_vector_scale", "jitter_scale"):
                new_entry["confirmed_axes"] = {"x": True, "y": True}
            params[param_key] = new_entry

    for seq in updated.get("sequences") or []:
        if not isinstance(seq, dict):
            continue
        pr = seq.setdefault("parameter_resolution", {})
        if isinstance(pr, dict):
            _update_param_dict(pr)
        dv = seq.get("depth_verification")
        if isinstance(dv, dict):
            rev_z_locked = locked.get("ReverseZ") if isinstance(locked, dict) else None
            flip_locked = locked.get("FlipDepth") if isinstance(locked, dict) else None
            rev_z_resolved = "depth.reverse_z.inconclusive" in resolved_check_map
            if isinstance(rev_z_locked, bool) or isinstance(flip_locked, bool) or rev_z_resolved:
                declared_z = dv.get("declared_reverse_z")
                if isinstance(rev_z_locked, bool):
                    observed_z = (not rev_z_locked) if flip_locked is True else rev_z_locked
                    dv["observed_depth_reverse_z"] = observed_z
                    if isinstance(dv.get("viewproj_reverse_z"), bool):
                        dv["depth_matches_viewproj"] = (observed_z == dv["viewproj_reverse_z"])
                    if isinstance(declared_z, bool) and observed_z != declared_z:
                        dv["status"] = "declaration_mismatch"
                    elif isinstance(dv.get("viewproj_reverse_z"), bool) and observed_z != dv["viewproj_reverse_z"]:
                        dv["status"] = "viewproj_mismatch_flip_resolvable"
                    elif dv.get("status") in (None, "inconclusive", "partial"):
                        dv["status"] = "visual_qa_confirmed"
                else:
                    if dv.get("status") in (None, "inconclusive", "partial"):
                        dv["status"] = "visual_qa_confirmed"
                    if isinstance(declared_z, bool) and isinstance(flip_locked, bool):
                        dv["observed_depth_reverse_z"] = (not declared_z) if flip_locked else declared_z
                        dv["depth_matches_viewproj"] = not flip_locked
                    elif isinstance(declared_z, bool) and rev_z_resolved and dv.get("observed_depth_reverse_z") is None:
                        dv["observed_depth_reverse_z"] = declared_z
                dv["visual_qa_resolution"] = resolved_check_map.get(
                    "depth.reverse_z.inconclusive",
                    rationale_by_param.get("ReverseZ")
                    or rationale_by_param.get("FlipDepth")
                    or "Confirmed by Visual QA.",
                )

    rec_seqs = ((updated.get("replay_recommendation") or {}).get("sequences")) or {}
    for sid, seq_rec in rec_seqs.items():
        if not isinstance(seq_rec, dict):
            continue
        params = seq_rec.get("parameters")
        if isinstance(params, dict):
            _update_param_dict(params)
            # Rebuild resolved_config and recommended_variants cleanly
            cfg_keys = (
                ("motion_vector_scale", "MotionVectorScale"),
                ("jitter_scale", "JitterScale"),
                ("reverse_z", "ReverseZ"),
                ("flip_depth", "FlipDepth"),
                ("motion_vectors_jitter_cancellation", "MotionVectorsJitterCancellation"),
                ("transpose_view_projection", "TransposeViewProjectionOnLoad"),
                ("tonemap", "Tonemap"),
            )
            active = [
                (pname, ckey)
                for pname, ckey in cfg_keys
                if isinstance(params.get(pname), dict) and params[pname].get("value") is not None
            ]
            seq_rec["resolved_config"] = {
                ckey: params[pname]["value"]
                for pname, ckey in active
                if params[pname].get("status") == "confirmed"
            }
            if active:
                import itertools
                seq_rec["recommended_variants"] = [
                    dict(zip((ckey for _, ckey in active), vals))
                    for vals in itertools.product(*(params[pname].get("candidates", [params[pname]["value"]]) for pname, _ in active))
                ]

    if resolved_check_map and isinstance(updated.get("findings"), list):
        for finding in updated["findings"]:
            if not isinstance(finding, dict):
                continue
            cid = str(finding.get("check_id") or "")
            if cid in resolved_check_map and finding.get("severity") == "warning":
                finding["severity"] = "info"
                finding["resolved_by_visual_qa"] = True
                finding["message"] = f"[Resolved by Visual QA] {resolved_check_map[cid]}"
        err_c, warn_c, info_c = count_grouped_findings(updated["findings"])
        if isinstance(updated.get("summary"), dict):
            updated["summary"]["findings"] = {"errors": err_c, "warnings": warn_c, "info": info_c}
        if isinstance(updated.get("integration_validation_summary"), dict):
            int_f = [f for f in updated["findings"] if not _is_spec_check_finding_id(str(f.get("check_id") or ""))]
            ie, iw, _ = count_grouped_findings(int_f)
            updated["integration_validation_summary"]["errors"] = ie
            updated["integration_validation_summary"]["warnings"] = iw
    if rec_seqs and isinstance(updated.get("integration_validation_summary"), dict):
        first_rec = next(iter(rec_seqs.values()))
        if isinstance(first_rec, dict):
            updated["integration_validation_summary"]["candidate_variants"] = len(
                first_rec.get("recommended_variants") or []
            )
    return updated


def _collect_single_workspace(
    workspace_root: Path,
    *,
    trusted_root: Path | None = None,
    relative_to_dir: Path | None = None,
    pre_validation_override: dict[str, Any] | None = None,
    post_validation_override: dict[str, Any] | None = None,
    video_manifest_override: dict[str, Any] | None = None,
) -> dict[str, Any]:
    rel_base = (relative_to_dir or workspace_root).resolve()
    pre_val_path = _select_workspace_json(
        workspace_root / "reports" / "pre-validation" / "dataset-validation.json",
        workspace_root / "dataset-validation.json",
        workspace_root,
    )
    post_val_path = next(
        (
            cand
            for cand in (
                workspace_root / "reports" / "post-validation.json",
                workspace_root / "reports" / "post-validation" / "post-validation.json",
                workspace_root / "dataset-spec-check" / "post-validation.json",
                workspace_root / "dataset-replay" / "reports" / "post-validation.json",
                workspace_root / "post-validation.json",
            )
            if _is_valid_workspace_file(cand, workspace_root)
        ),
        workspace_root / "reports" / "post-validation.json",
    )
    replay_manifest_path = next(
        (
            cand
            for cand in (
                workspace_root / "results" / "replay-manifest.json",
                workspace_root / "dataset-replay" / "results" / "replay-manifest.json",
                workspace_root / "dataset-replay" / "replay-manifest.json",
                workspace_root / "replay-manifest.json",
            )
            if _is_valid_workspace_file(cand, workspace_root)
        ),
        workspace_root / "results" / "replay-manifest.json",
    )
    video_manifest_path = next(
        (
            cand
            for cand in (
                workspace_root / "videos" / "video-manifest.json",
                workspace_root / "video-generation" / "video-manifest.json",
                workspace_root / "video-manifest.json",
            )
            if _is_valid_workspace_file(cand, workspace_root)
        ),
        workspace_root / "videos" / "video-manifest.json",
    )

    pre_validation = (
        pre_validation_override
        if pre_validation_override is not None
        else (
            _assemble_modular_pre_validation(workspace_root)
            or _read_workspace_json(pre_val_path, workspace_root)
        )
    )
    post_validation = (
        post_validation_override
        if post_validation_override is not None
        else _read_workspace_json(post_val_path, workspace_root)
    )
    replay_manifest = _read_workspace_json(replay_manifest_path, workspace_root)
    video_manifest = (
        video_manifest_override
        if video_manifest_override is not None
        else _read_workspace_json(video_manifest_path, workspace_root)
    )

    bound_root = (trusted_root or workspace_root).resolve()
    if pre_validation is None and replay_manifest is not None:
        raw_val_report = replay_manifest.get("validation_report")
        if isinstance(raw_val_report, str) and raw_val_report:
            ext_pre_path = Path(raw_val_report).expanduser()
            if not ext_pre_path.is_absolute():
                ext_pre_path = workspace_root / ext_pre_path
            if _is_valid_workspace_file(ext_pre_path, bound_root):
                candidate_pre = _read_json_file(ext_pre_path)
                if candidate_pre is not None and _matches_replay_validation_scope(
                    candidate_pre, replay_manifest
                ):
                    pre_validation = candidate_pre

    pre_validation = _sanitize_pre_validation_diagnostics(
        pre_validation,
        workspace_root,
        rel_base,
    )

    results_dir = replay_manifest_path.parent if replay_manifest is not None else workspace_root / "results"
    post_by_id: dict[str, dict[str, Any]] = {}
    if post_validation and isinstance(post_validation.get("variants"), list):
        for item in post_validation["variants"]:
            if isinstance(item, dict) and isinstance(item.get("variant_id"), str):
                post_by_id[item["variant_id"]] = item

    video_output_root = workspace_root
    if video_manifest and isinstance(video_manifest.get("output_dir"), str):
        raw_vod = Path(video_manifest["output_dir"]).expanduser()
        if raw_vod.is_dir() and not raw_vod.is_symlink():
            video_output_root = raw_vod.resolve()

    video_by_id: dict[str, dict[str, Any]] = {}
    comparison_video_rel: str | None = None
    if video_manifest:
        for item in video_manifest.get("videos", []) or []:
            if not isinstance(item, dict):
                continue
            vid = item.get("variant_id")
            out_path = item.get("output_path")
            rel_video = None
            if isinstance(out_path, str):
                cand = Path(out_path)
                if not cand.is_absolute():
                    cand = video_manifest_path.parent / cand
                if _is_valid_workspace_file(cand, workspace_root) or _is_valid_workspace_file(cand, video_output_root):
                    rel_video = _rel_posix(cand, rel_base)
                else:
                    fallback = workspace_root / "videos" / Path(out_path).name
                    if _is_valid_workspace_file(fallback, workspace_root):
                        rel_video = _rel_posix(fallback, rel_base)
            if isinstance(vid, str):
                video_by_id[vid] = {**item, "relative_video_path": rel_video}

        comp_raw = video_manifest.get("comparison_video")
        if isinstance(comp_raw, dict):
            comp_raw = comp_raw.get("output_path")
        if isinstance(comp_raw, str):
            comp_path = Path(comp_raw)
            if not comp_path.is_absolute():
                comp_path = video_manifest_path.parent / comp_path
            if _is_valid_workspace_file(comp_path, workspace_root) or _is_valid_workspace_file(comp_path, video_output_root):
                comparison_video_rel = _rel_posix(comp_path, rel_base)
        if comparison_video_rel is None:
            fallback_comp = workspace_root / "videos" / "comparison.mp4"
            if _is_valid_workspace_file(fallback_comp, workspace_root):
                comparison_video_rel = _rel_posix(fallback_comp, rel_base)

    dataset_path = (
        (replay_manifest or {}).get("dataset")
        or (pre_validation or {}).get("dataset")
        or (post_validation or {}).get("dataset")
    )
    if dataset_path is None and video_manifest is not None:
        raw_rm = video_manifest.get("replay_manifest")
        if isinstance(raw_rm, str) and raw_rm:
            rm_cand = Path(raw_rm).expanduser()
            if not rm_cand.is_absolute():
                rm_cand = workspace_root / rm_cand
            if _is_valid_workspace_file(rm_cand, bound_root):
                rm_data = _read_json_file(rm_cand)
                if rm_data and isinstance(rm_data.get("dataset"), str):
                    dataset_path = rm_data["dataset"]

    sample = (
        (replay_manifest or {}).get("sample")
        or (post_validation or {}).get("sample")
        or (
            "nss"
            if str((pre_validation or {}).get("profile", "")).startswith("nss")
            else ("nfru" if str((pre_validation or {}).get("profile", "")).startswith("nfru") else None)
        )
    )
    sequence = (
        (replay_manifest or {}).get("sequence")
        or (post_validation or {}).get("sequence")
        or (
            pre_validation["sequences"][0]["sequence"]
            if pre_validation and pre_validation.get("sequences")
            else "0000"
        )
    )
    dataset_exposure = float(
        (replay_manifest or {}).get("dataset_exposure")
        or (video_manifest or {}).get("scene_exposure")
        or 1.0
    )
    seq_frame_exposures = _load_sequence_frame_exposures(
        dataset_path,
        str(sequence),
        sample,
        dataset_exposure,
    )

    enriched_variants: list[dict[str, Any]] = []
    frame_union: list[str] = []
    seen_frames: set[str] = set()

    raw_variants = (replay_manifest or {}).get("variants", [])
    if not isinstance(raw_variants, list):
        raw_variants = []

    for variant in raw_variants:
        if not isinstance(variant, dict):
            continue
        vid = str(variant.get("variant_id", ""))
        cfg_path = _resolve_variant_artifact(results_dir, workspace_root, variant.get("config_path"))
        log_path = _resolve_variant_artifact(results_dir, workspace_root, variant.get("log_path"))
        exr_dir = _resolve_variant_artifact(results_dir, workspace_root, variant.get("output_exr_dir"))

        config_json = _read_workspace_json(cfg_path, workspace_root) if cfg_path else None
        log_tail = _read_text_tail(log_path) if log_path else None
        exr_frames = _list_exr_frames(exr_dir, workspace_root) if exr_dir else []
        rel_exr_dir = (
            _rel_posix(exr_dir, rel_base)
            if exr_dir and exr_dir.is_dir() and not _has_symlink_component(exr_dir, workspace_root) and _safe_within(exr_dir, workspace_root)
            else None
        )

        video_entry = video_by_id.get(vid)
        if not exr_frames and video_entry and isinstance(video_entry.get("frames"), list):
            exr_frames = [str(f) for f in video_entry["frames"] if isinstance(f, str)]

        for fname in exr_frames:
            if fname not in seen_frames:
                seen_frames.add(fname)
                frame_union.append(fname)

        rel_video = video_entry.get("relative_video_path") if video_entry else None
        if rel_video is None:
            candidate_mp4 = workspace_root / "videos" / f"{vid}.mp4"
            if _is_valid_workspace_file(candidate_mp4, workspace_root):
                rel_video = _rel_posix(candidate_mp4, rel_base)

        v_params = variant.get("parameters") if isinstance(variant.get("parameters"), dict) else {}
        has_exposure_override = bool(
            v_params.get("exposure_override") is True
            or (isinstance(config_json, dict) and "Exposure" in config_json)
        )
        if sample == "nfru":
            nfru_tm = v_params.get("tonemap")
            if not isinstance(nfru_tm, bool) and isinstance(config_json, dict):
                nfru_tm = config_json.get("Tonemap", True)
            if not isinstance(nfru_tm, bool):
                nfru_tm = True
            manifest_ics = (replay_manifest or {}).get("input_color_space") or (video_manifest or {}).get("input_color_space")
            if nfru_tm:
                v_color_space = "reinhard_tonemapped"
            elif manifest_ics == "ldr":
                v_color_space = "ldr"
            else:
                v_color_space = "linear_hdr"
            display_gain = 1.0 if (nfru_tm or v_color_space == "ldr") else float(v_params.get("exposure") or dataset_exposure or 1.0)
            uses_frame_exposures = (v_color_space == "linear_hdr") and not has_exposure_override
            reinhard_exp = float(v_params.get("exposure") or dataset_exposure or 1.0)
        else:
            v_color_space = "linear_hdr"
            display_gain = float(v_params.get("exposure") or dataset_exposure or 1.0)
            uses_frame_exposures = not has_exposure_override
            reinhard_exp = display_gain

        frame_exposures_map: dict[str, float] = {}
        if uses_frame_exposures:
            raw_vid_fe = video_entry.get("frame_exposures") if isinstance(video_entry, dict) else None
            if isinstance(raw_vid_fe, dict) and raw_vid_fe:
                for k, v in raw_vid_fe.items():
                    if isinstance(k, str) and isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(float(v)) and float(v) > 0:
                        frame_exposures_map[k] = float(v)
            elif seq_frame_exposures:
                for fname in exr_frames:
                    stem = Path(fname).stem
                    if stem.isdigit():
                        frame_exposures_map[fname] = seq_frame_exposures.get(
                            int(stem),
                            display_gain if display_gain > 0 else 1.0,
                        )

        post_entry = post_by_id.get(vid)
        enriched_variants.append({
            **variant,
            "config_content": config_json,
            "log_tail": log_tail,
            "frames": exr_frames,
            "resolved_exr_dir": str(exr_dir.resolve()) if exr_dir and exr_dir.is_dir() else None,
            "relative_exr_dir": rel_exr_dir,
            "color_space": v_color_space,
            "reinhard_exposure": reinhard_exp if reinhard_exp > 0 else 1.0,
            "display_gain": display_gain if display_gain > 0 else 1.0,
            "frame_exposures": frame_exposures_map,
            "post_validation": post_entry,
            "video": video_entry,
            "relative_video_path": rel_video,
        })

    reference_variants: list[dict[str, Any]] = []
    allowed_ref_ids = {"__ref_ground_truth__", "__ref_dataset_result__"}
    ds_root_confined = (
        Path(dataset_path).expanduser().resolve()
        if isinstance(dataset_path, str) and dataset_path
        else None
    )
    if video_manifest and isinstance(video_manifest.get("reference_videos"), list):
        for ref_item in video_manifest["reference_videos"]:
            if not isinstance(ref_item, dict):
                continue
            ref_id = ref_item.get("variant_id")
            if not isinstance(ref_id, str) or ref_id not in allowed_ref_ids:
                continue
            out_path = ref_item.get("output_path")
            rel_ref_video = None
            if isinstance(out_path, str):
                cand = Path(out_path)
                if not cand.is_absolute():
                    cand = video_manifest_path.parent / cand
                if _is_valid_workspace_file(cand, workspace_root) or _is_valid_workspace_file(cand, video_output_root):
                    rel_ref_video = _rel_posix(cand, rel_base)
                else:
                    fallback = workspace_root / "videos" / Path(out_path).name
                    if _is_valid_workspace_file(fallback, workspace_root):
                        rel_ref_video = _rel_posix(fallback, rel_base)
            ref_exr_dir_str = ref_item.get("input_dir")
            ref_exr_dir: Path | None = None
            if isinstance(ref_exr_dir_str, str) and ref_exr_dir_str and ds_root_confined and ds_root_confined.is_dir():
                raw_ref_dir = Path(ref_exr_dir_str).expanduser()
                if not _has_symlink_component(raw_ref_dir, ds_root_confined):
                    resolved_ref = raw_ref_dir.resolve()
                    if _safe_within(resolved_ref, ds_root_confined) and resolved_ref.is_dir():
                        ref_exr_dir = resolved_ref
            ref_cs = str(ref_item.get("color_space") or ("linear_hdr" if sample == "nss" else "ldr"))
            ref_exp = float(ref_item.get("scene_exposure") or dataset_exposure or 1.0)
            ref_display_gain = 1.0 if ref_cs in ("ldr", "reinhard_tonemapped") else ref_exp
            reference_variants.append({
                "variant_id": ref_id,
                "display_label": str(ref_item.get("label") or ref_id),
                "role": str(ref_item.get("role") or "reference"),
                "is_reference": True,
                "status": "REF",
                "parameters": {},
                "color_space": ref_cs,
                "reinhard_exposure": ref_exp if ref_exp > 0 else 1.0,
                "display_gain": ref_display_gain if ref_display_gain > 0 else 1.0,
                "alignment_note": str(ref_item.get("alignment_note") or ""),
                "frame_mapping": ref_item.get("frame_mapping") if isinstance(ref_item.get("frame_mapping"), dict) else {},
                "frames": list(ref_item.get("frames") or []),
                "resolved_exr_dir": str(ref_exr_dir) if ref_exr_dir is not None else None,
                "relative_exr_dir": None,
                "frame_exposures": ref_item.get("frame_exposures") if isinstance(ref_item.get("frame_exposures"), dict) else {},
                "video": {**ref_item, "relative_video_path": rel_ref_video},
                "relative_video_path": rel_ref_video,
            })

    frame_union.sort(key=_natural_frame_sort_key)

    profile = (
        (pre_validation or {}).get("profile")
        or (post_validation or {}).get("profile")
    )
    scale = (
        (replay_manifest or {}).get("scale")
        or (pre_validation or {}).get("scale")
        or (post_validation or {}).get("scale")
        or "x2"
    )

    if pre_validation is None:
        spec_stage: dict[str, Any] = {"status": "NOT_RUN", "errors": 0, "warnings": 0, "files_scanned": 0}
        integration_stage: dict[str, Any] = {
            "status": "NOT_RUN",
            "errors": 0,
            "warnings": 0,
            "checks_run": [],
            "candidate_variants": 0,
        }
    elif isinstance(pre_validation.get("spec_check_summary"), dict) and isinstance(
        pre_validation.get("integration_validation_summary"), dict
    ):
        spec_stage = deepcopy(pre_validation["spec_check_summary"])
        integration_stage = deepcopy(pre_validation["integration_validation_summary"])
    else:
        all_f = [f for f in (pre_validation.get("findings") or []) if isinstance(f, dict)]
        spec_f = [f for f in all_f if _is_spec_check_finding_id(str(f.get("check_id") or ""))]
        int_f = [f for f in all_f if not _is_spec_check_finding_id(str(f.get("check_id") or ""))]
        spec_err, spec_warn, _ = count_grouped_findings(spec_f)
        int_err, int_warn, _ = count_grouped_findings(int_f)
        legacy_unreplayable = (
            pre_validation.get("replayable") is False
            or pre_validation.get("status") == "FATAL"
            or spec_err > 0
        )
        rec_seqs = ((pre_validation.get("replay_recommendation") or {}).get("sequences")) or {}
        cand_count = len(((rec_seqs.get(sequence) or {}).get("recommended_variants")) or [])
        check_mode = str(pre_validation.get("check_mode") or "all")
        spec_stage = {
            "status": "NOT_RUN"
            if check_mode not in ("all", "spec-check")
            else ("FAIL" if legacy_unreplayable else "PASS"),
            "errors": spec_err,
            "warnings": spec_warn,
            "files_scanned": int(((pre_validation.get("summary") or {}).get("files_scanned")) or 0),
        }
        integration_stage = {
            "status": "NOT_RUN"
            if check_mode == "spec-check"
            else ("FAIL" if (int_err > 0 or (pre_validation.get("status") == "FAIL" and not legacy_unreplayable)) else "PASS"),
            "errors": int_err,
            "warnings": int_warn,
            "checks_run": [] if check_mode == "spec-check" else [check_mode],
            "candidate_variants": cand_count,
        }

    if replay_manifest is None and post_validation is None:
        dataset_replay_status = "NOT_RUN"
    elif (replay_manifest or {}).get("status") == "DRY_RUN":
        dataset_replay_status = "DRY_RUN"
    elif (replay_manifest or {}).get("status") in ("FAIL", "FATAL") or (post_validation or {}).get(
        "status"
    ) in ("FAIL", "FATAL"):
        dataset_replay_status = "FAIL"
    else:
        dataset_replay_status = "PASS"

    if video_manifest is None:
        video_stage_status = "NOT_RUN"
    elif video_manifest.get("status") in ("FAIL", "FATAL"):
        video_stage_status = "FAIL"
    else:
        video_stage_status = str(video_manifest.get("status", "PASS"))

    stages = {
        "dataset_spec_check": spec_stage["status"],
        "integration_validation": integration_stage["status"],
        "dataset_replay": dataset_replay_status,
        "video_generation": video_stage_status,
    }
    active_statuses = [status for status in stages.values() if status != "NOT_RUN"]
    if not active_statuses:
        overall_status = "EMPTY"
    elif any(status in ("FAIL", "FATAL") for status in active_statuses):
        overall_status = "FAIL"
    elif all(status in ("PASS", "DRY_RUN") for status in active_statuses):
        overall_status = "PASS"
    else:
        overall_status = active_statuses[-1]

    top_dirs = [
        f"{entry.name}/"
        for entry in sorted(workspace_root.iterdir(), key=lambda p: p.name)
        if entry.is_dir() and not entry.is_symlink()
    ]
    parent_index = workspace_root.parent / "index.html"
    has_parent_batch = (
        workspace_root.parent != workspace_root
        and parent_index.is_file()
        and not parent_index.is_symlink()
    )

    validation_only = bool(
        pre_validation is not None
        and replay_manifest is None
        and post_validation is None
        and video_manifest is None
        and not enriched_variants
    )

    summary_json = _read_workspace_json(workspace_root / "summary.json", workspace_root)
    pipeline_mode = bool(
        _is_valid_workspace_file(_find_modular_json(workspace_root, "variant-plan.json"), workspace_root)
        or (isinstance(summary_json, dict) and str(summary_json.get("skill") or "").endswith("integration-debug"))
    )

    visual_qa = _read_workspace_json(workspace_root / "reports" / "visual-qa.json", workspace_root)
    if isinstance(visual_qa, dict):
        visual_qa = _sanitize_visual_qa_payload(visual_qa)
        for finding in visual_qa.get("verified_findings") or []:
            if not isinstance(finding, dict):
                continue
            normalized_imgs: list[str] = []
            for img_ref in finding.get("evidence_images") or []:
                safe_rel = _sanitize_evidence_image_ref(img_ref, workspace_root, rel_base)
                if safe_rel is not None:
                    normalized_imgs.append(safe_rel)
            finding["evidence_images"] = normalized_imgs
        pre_validation = _apply_visual_qa_resolutions_to_pre_validation(
            pre_validation,
            visual_qa,
            replay_manifest=replay_manifest,
        )
        if isinstance(pre_validation, dict) and isinstance(pre_validation.get("integration_validation_summary"), dict):
            integration_stage = deepcopy(pre_validation["integration_validation_summary"])
            stages["integration_validation"] = integration_stage["status"]
    else:
        visual_qa = None

    return {
        "schema_version": SCHEMA_VERSION,
        "mode": "workspace",
        "pipeline_mode": pipeline_mode,
        "validation_only": validation_only,
        "workspace_name": workspace_root.name,
        "workspace": str(workspace_root),
        "parent_batch_report": _rel_posix(parent_index, rel_base) if has_parent_batch else None,
        "dataset": dataset_path,
        "sample": sample,
        "profile": profile,
        "sequence": sequence,
        "scale": scale,
        "dataset_exposure": dataset_exposure,
        "overall_status": overall_status,
        "stages": stages,
        "stage_details": {
            "dataset_spec_check": spec_stage,
            "integration_validation": integration_stage,
        },
        "pre_validation": pre_validation,
        "replay_manifest": replay_manifest,
        "post_validation": post_validation,
        "video_manifest": video_manifest,
        "comparison_video_rel": comparison_video_rel,
        "visual_qa": visual_qa,
        "variants": enriched_variants,
        "reference_variants": reference_variants,
        "frames": frame_union,
        "top_dirs": top_dirs,
        "fps": int((video_manifest or {}).get("fps") or 30),
    }


def _is_single_workspace(directory: Path) -> bool:
    markers = (
        directory / "reports" / "spec-check.json",
        directory / "reports" / "motion-analysis.json",
        directory / "reports" / "depth-analysis.json",
        directory / "reports" / "jitter-analysis.json",
        directory / "reports" / "exposure-analysis.json",
        directory / "reports" / "optical-flow-analysis.json",
        directory / "reports" / "post-validation.json",
        directory / "reports" / "pre-validation" / "dataset-validation.json",
        directory / "reports" / "post-validation" / "post-validation.json",
        directory / "results" / "replay-manifest.json",
        directory / "videos" / "video-manifest.json",
        directory / "dataset-spec-check" / "spec-check.json",
        directory / "dataset-spec-check" / "post-validation.json",
        directory / "motion-analysis" / "motion-analysis.json",
        directory / "depth-analysis" / "depth-analysis.json",
        directory / "jitter-analysis" / "jitter-analysis.json",
        directory / "exposure-analysis" / "exposure-analysis.json",
        directory / "optical-flow-analysis" / "optical-flow-analysis.json",
        directory / "plan-variants" / "variant-plan.json",
        directory / "dataset-replay" / "results" / "replay-manifest.json",
        directory / "dataset-replay" / "replay-manifest.json",
        directory / "video-generation" / "video-manifest.json",
        directory / "spec-check.json",
        directory / "motion-analysis.json",
        directory / "depth-analysis.json",
        directory / "jitter-analysis.json",
        directory / "exposure-analysis.json",
        directory / "optical-flow-analysis.json",
        directory / "dataset-validation.json",
        directory / "post-validation.json",
        directory / "replay-manifest.json",
        directory / "video-manifest.json",
    )
    return any(_is_valid_workspace_file(marker, directory) for marker in markers)


def _encode_rel_url_path(rel_posix_path: str) -> str:
    return "/".join(
        part if part in ("", ".", "..") else quote(part, safe="")
        for part in rel_posix_path.split("/")
    )


def collect_workspace_data(
    workspace: Path,
    *,
    relative_to_dir: Path | None = None,
    pre_validation_override: dict[str, Any] | None = None,
    post_validation_override: dict[str, Any] | None = None,
    video_manifest_override: dict[str, Any] | None = None,
) -> dict[str, Any]:
    if not workspace.exists():
        raise HtmlReportError(f"Workspace directory does not exist: {workspace}")
    if workspace.is_symlink() or not workspace.is_dir():
        raise HtmlReportError(f"Workspace path must be a non-symlink directory: {workspace}")

    workspace_root = workspace.expanduser().resolve()
    rel_base = (relative_to_dir or workspace_root).resolve()
    if (
        _is_single_workspace(workspace_root)
        or pre_validation_override is not None
        or post_validation_override is not None
        or video_manifest_override is not None
    ):
        return _collect_single_workspace(
            workspace_root,
            trusted_root=workspace_root,
            relative_to_dir=rel_base,
            pre_validation_override=pre_validation_override,
            post_validation_override=post_validation_override,
            video_manifest_override=video_manifest_override,
        )

    child_workspaces: list[dict[str, Any]] = []
    for entry in sorted(workspace_root.iterdir(), key=lambda p: p.name):
        if entry.is_dir() and not entry.is_symlink() and _is_single_workspace(entry):
            child_data = _collect_single_workspace(entry, trusted_root=workspace_root)
            rel_child_report = _rel_posix(entry / "index.html", rel_base)
            child_data["relative_report_path"] = _encode_rel_url_path(rel_child_report)
            child_data["parent_batch_report"] = "../index.html"
            child_data["parent_batch_name"] = workspace_root.name
            child_workspaces.append(child_data)

    if child_workspaces:
        overall = (
            "FAIL"
            if any(c["overall_status"] in ("FAIL", "FATAL") for c in child_workspaces)
            else "PASS"
        )
        return {
            "schema_version": SCHEMA_VERSION,
            "mode": "batch",
            "validation_only": all(bool(c.get("validation_only")) for c in child_workspaces),
            "workspace_name": workspace_root.name,
            "workspace": str(workspace_root),
            "overall_status": overall,
            "children": child_workspaces,
        }

    raise HtmlReportError(
        f"No validation, replay, or video manifests found in workspace: {workspace_root}"
    )


def _safe_json_for_script(payload: dict[str, Any]) -> str:
    # Escape characters that could terminate <script> or alter HTML parsing.
    serialized = json.dumps(payload, ensure_ascii=False)
    return (
        serialized.replace("&", "\\u0026")
        .replace("<", "\\u003c")
        .replace(">", "\\u003e")
        .replace("\u2028", "\\u2028")
        .replace("\u2029", "\\u2029")
    )


def _check_not_inside_dataset(output_path: Path, payload: dict[str, Any]) -> None:
    expanded = output_path.expanduser()
    if expanded.is_symlink():
        raise HtmlReportError(f"Output HTML path must not be a symlink: {expanded}")
    resolved_output = expanded.resolve()
    datasets: list[str] = []
    if isinstance(payload.get("dataset"), str):
        datasets.append(payload["dataset"])
    for child in payload.get("children", []) or []:
        if isinstance(child, dict) and isinstance(child.get("dataset"), str):
            datasets.append(child["dataset"])
    for raw_ds in datasets:
        if not raw_ds:
            continue
        ds_root = Path(raw_ds).expanduser().resolve()
        if resolved_output == ds_root or ds_root in resolved_output.parents:
            raise HtmlReportError(
                f"Output HTML path {resolved_output} must be outside the read-only source dataset {ds_root}."
            )


_FAVICON_DATA_URI = (
    "data:image/jpeg;base64,/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAYEBAUEBAYFBQUGBgYHCQ4JCQgICRINDQoOFRIWFhUSFBQXGiEc"
    "FxgfGRQUHScdHyIjJSUlFhwpLCgkKyEkJST/2wBDAQYGBgkICREJCREkGBQYJCQkJCQkJCQkJCQkJCQkJCQkJCQkJCQkJCQkJCQkJCQkJCQk"
    "JCQkJCQkJCQkJCQkJCT/wAARCABgAGADASIAAhEBAxEB/8QAHQAAAgEFAQEAAAAAAAAAAAAABQcGAAIDBAgBCf/EAD0QAAIBAwIEAwUFBgUF"
    "AQAAAAECAwQFEQAGBxIhMRNBUQgiMmFxFIGCkaEVI0JScvAWM2JzwRckNJKxwv/EABoBAQADAQEBAAAAAAAAAAAAAAQBAwUAAgb/xAAtEQAB"
    "AwIEAwgCAwAAAAAAAAABAAIDBBESITFBE1FhFCIycYGhscHR8AVC8f/aAAwDAQACEQMRAD8A6g1Wq0L3NuW1bQslTer1VpS0VMvM7t1JPkqj"
    "zYnoAO+utfRciM00VPE800iRRRqWd3YKqgdySegGklv72qts7dkkottU7bhrFypnDeHSqf68Zf8ACMfPSL4t8cb5xOqnpEaS3WBG/dUCN1kx"
    "2aYj4m+Xwjyz30tSdOipd3o75tmpm7j9pDiRf3fkvYtMLdobbEIsfjOX/XUHrd47luLl6zcN4qWPUmStkb/9aEE6ldi4f1dwpDc7vVR2W1KM"
    "moqRhn/pXufv+7Olxwg5MCFUVjIG45XWHz0A1J6BC6LeW5ra4ei3FeKZh2MVbIP+dTjbvtJ8SdvuniXpLvAD1huUIkz+MYf9dR+98N6ylof2"
    "tYqqO/WojJnpRl4/XmQdfy+8DUP6ah8I0cF1NWRztxxOv8joQcwehXYWwPar2vuSSKi3JA23a18KJnfxKVz/AF4yn4hj56dsUsc8aSxOskbq"
    "GV1IIYHsQR3GvmedM7hBx2vfDGqjoqgy3Lbzt+8oWbLQ57tCT8J/0/Cfkeuhy027U5kuxXcmqGhu3NxWvdlmpbzZquOroapOeOVP1BHcMD0I"
    "PUHRIaGr1bJIkSNJI6oiAszMcBQO5J9NcVcduJNfxKu3j0knhbXoJ2golLgGaQD3pmXv18umAOncnTz9p3e8m3NlxWKjdlq74zRSFGwy0y4M"
    "mD5c2Qv0J1yVX0a0c1Mq1UcgMKviA8wTmySrEjAIHcddPpIcuIUGqns4RtK0YXgiimMkHjF1KRsWK8jdPewO+PQ+us9osVwvtR4NDTl8fFIe"
    "iJ9T/Z17cXhuVQn7MtzwxRQqHSMtJzEfFIf5cnrjsNblTuJ/8OUFqoWngxz/AGgqMCUk9MEdTrRiDCSXnIe6HIZcI4YzPPbr+7oxHLtzZHvI"
    "sd9vKfxH/wAeBv8Ak/mfpqN3zcNz3FVfaLlVPMR8Cdkj+Sr2H/3WiIJfCaQQyeGh5WYIeVT6E9hrwQTOrssUhWMZchDhR6n0+/UPmxDCMhy/"
    "dVENE1j+K7vP5n65DyRGwblu2160VlprJKaT+JR1SQejL2OpulXsziWeS4CLa24pOgqUH/aVTf6h/CT88H5nS2MUohE3hyeETyiTlPKT6Z7Z"
    "1Z5H08+mjuFxYFdNRMkfxR3X8xr68x0KPbs2PfdmVIhu1GUic4iqY/ehm/pb/g4Py0AOpxt/fslv2dftsXw1tXTVlIFt8Ui8ywS5+LLdVXse"
    "meo6ahJRynicrcmcc2DjPpnVMT3m7ZBpvzV0JktaTUbjdNLgDxfl4bbjWhuM7HbtykC1Sk5FM56Cdfp2b1X5ga7eRldQysGUjIIOQR6jXzLb"
    "p3H3HXaPsub/AH3dsL9kVspkuFhZaYljlnpyMxMfoAU/CNU1Mf8AYJ8Ttik17SN4S/8AE65qa9V/YscNFTU5Ukucc8hB7DDN598aVtdJRR2i"
    "GNI6gXBpGMrOQEMeByjl7hs5J6+Y1I94w0u4d9bwrK24wUcorqmRFcFvHxKQFGOxwPPp01FqyfxoHJgaUEqkc7tllC9x06HOR37a0WR2jHks"
    "t7scxzOR/fMbp67t3rdOCfD/AGNbtkClof2zbxcK25GnSR6mUhCVywI6c35YAxojvS8ybis3BC8VFvp6Gauugllhgj5I+Yyx5ZV8gx978Wld"
    "tXjnd9u7bi21cbJYtzWulbnpIrtT+IaY+in06noe3bOOmsO6eOm5N3T7cqLlS2oSbeq/tdMYYmRXbmUhWHNjlHIoAGOg0Hhm+nqtLELKae0J"
    "xV3Ed4bi2LTSUtJYfGhSWCKBQ8zYSQuz9yScD6ADTO3PxIvNp4+bf2ZSJRJZrlTwJXQmmQtUmRXGWbGfdCgAdu+c51ynu/dtZvfdNduOuip4"
    "6uukWR46cHkBCqowCSf4R56mF54ibuunFK17tqrRQR3uhRPBpUz4TCIP8Xv5BGWyOYYx5angkgAD/V5MzWk4jb8BObb28azd2+OIPDm40tv/"
    "AMLW631cVHQRUqItOIWCKVIGc9c/I4xjGk5wuuTWrY+7LisEM8lOkUqpMgZCwU4yPPrg/drXsHEHdlk33uK/UlmpZbpeI5YqundGKRid1OUA"
    "bPflwckYP36iVq3TV2Ox3WyRR0zQXJQkzvksvL090g4/+6vp28NxLtLe9lm/ykPbIOFGQTdp9A4E+yaBr34i8OKOr3D4ElVFfIKQVCIEIjd1"
    "Vu3bIcj7hojuDf8AdrDxJo9mUVrof2HHNTU6UBpgfFRuU84PkQT0I/l6+elFS7urY9qybXQUyUc9UtS05DeIjAjrkHsMemdO+11+5y9BPPun"
    "Z9VaoQjSXkhRVmIYLKMnAJ6jPzz30KsjBbci6xZKfsj7PAwkuwjOwvaxFgRfXLXPJKzjfj/qhe8AY5ou3+0mpV7K24HsvFOnomflgvFNLSMD"
    "2LgeIh+uUI/FqDcQbxT7u35drnQEtSTSgRPjHMiqF5vv5c6LcLg9t4jbWqVyOS50/wCTOF/UE/XV1NAezNa7YD4X0NPJgYwO1sPhaPEOiSi"
    "4lbiouaSIRXWo+IAgfvCSfpg6CV8NLb62opqCpatjBCw1CKUDA9c8p66Z/tPWGSz8T6xxFGtNdY465HGFYty8jjPmAyZwf5tLuntVytNDT7h"
    "gjcRxS+HHUIQQJR1H5A/pp8LsTAQomIYbE9AOaG3OqkqFhpJIqdGo1Kc0UYUyZOSWI+IgnufLWG3UlfVSyPQQyySU6GZzGMlFHQt9Our5SqS"
    "JNIyTs452C9CDk9CfX8++rZ5Yk5pqJpqcyMwMQY+4h7Dm7t5+Wq5AcyrGEWAIW/PZ9xVUrQzUtRM0HOzK3KeXkBLdvQKc/TW7WXG7veaGaos"
    "yJN4bU6QOXzMJEzgsW5j7sox16AjQD7fXzNj7XUsSSf8ANY5JGCe/mMDReGy3mbw2qBcmXAkXlDko/Yd+x+Y1W0v2USthFsfX31W7Tzbloaq"
    "athtAVKimWnMYTmjFPG6RlO5JXPKhJPXmPXz0NWy7ht8zpFRVNLzSMmOnKCpwRzHp07E5+urK2kvVO8rk3MxAkl3LgkHJJP3g6GJWVURXkqZ"
    "0KnI5ZCMHOc/nqCXnVeo44dWDW3toslfDWRSpJWq4edBKrNg86noD0+msVNSNVSBEQFj541cpnrXRXkkl5RyrzMTyjPYZ7DqdMXbu2YbPbhc"
    "65VLH/Kjb+I+p+Q1dDFjzdoFTV1bKdvU5AIZQbcW30izVI6uMhD3b5n0H9nR/h9T/AG/iLtmBR0a5wHoO4Dhj1OM9B5Z0Au95eWVz1eTz6Z"
    "5fu8vv/PU69mazzX/irBXyc7w2mmlqnJZcB2HhoMD5uT3/AIdRUVDQ0tZoj0sUj3h0hzTf9qPYz7l2ML5R06zVtjLSsOXLGnbHiY+a4VvoG"
    "1yLRxz1cE0cdUY0RTLiR+UEr/L6kg9tfR+SNJY2jkRXRgVZWGQwPcEeY1xTxr4SJw23LUTjx12/cFke3zInOIpO/wBnbr0x1wfNfmDotFMPA"
    "5adVHliCWElZLV0sVH4cHLG7sHZVVzkDOW6E9u2rIqZJIwqsY5cnmJIdGHlgDqD/fTVs00ElKsfgESq5YzF8llI6Ajt5d+/XWankNQ1PG/2K"
    "Pp4aHw0B6ebk9u/c6W43VGgyyUh2bSwUFxasqBFO0SkorqeXOD3BHyGjUF6F0jqZa2+w28xYKRilDGXoSQuMdfL7+uBqLUNbyEgOpwjD3WU+"
    "R9Og0R27PUi2VEtJdTSyK0kpg5UPiiOLmBXm/i5sDHp1Gca93OCzUNzWNeZJVjvtwjpaimSjvEdzilH73NN4fIcj3fPOQe+gdVa1klLxyYXz"
    "GOY9z/fXRHeMD0twpENWapXTxOcIihWLYZPd6cy8oVvmDjpgnFHKnVGKk+Q5sHqcdB3P6/foT3nKyU1zbB8ehRjY+0jcL3TR5YwsokZ2AGAP"
    "i6Antg6L76vyy1jQ055KaEeGgzjAHb89GYvB2VtQzvyrcbhCqgdByRY7/CMZ+nl89Ki6XN6udnLcx9fTVrpDhDAsSka6tqXVDvC3IfZ+lZVV"
    "Yc4OSo7Dl6D8+n6a7F9l7Yb7U2H+2KyEx19+ZakqygMlOBiJT9QWf8AENIHgDwgn4m7kWuuMBG3bdIGqnIwKlx1ECnzz3b0X5ka7hRVjVUR"
    "VVVAAVRgAegGgzuHhC+phjw5r3Qvcu2rVu+y1NlvVGlXQ1K8rxt3B8mU9wwPUEdQdFNVo6vXDvFvgVf+F9RNW0qvc9uyH3K1Uy0Az0WYD4T/"
    "AKvhPy7aWMcaS9CyjX0ukRJY2jkVXRwVZWGQwPcEeY0mN++yztLc8ktbYZH25XOSxWBOemc/OLI5fwkD5abFVbPR3w7tXIkFqrQfEpVMvyXr"
    "+mvHopw2HoZFP+1pp3v2bOJu25WegoKS8Qr1EtvnAbH9DlW/LOgTWvidYm8Ofbu5YSPWjlYfmARpzHQPHisgStqG5tAPt+VGrVtS73SQLQWe"
    "okbyYQ4UfMk9PTUxtu3LNsYC43+phrrko5o6ONudUPq58/p21iWn4rXweBBYNzzA9MfZJQP1AGi1l9mriduaVXuFHTWaFupkr6gFv/ROZifr"
    "jVTzEzQoTqOsqu7M4NbuG3ufU/Q9UvN17rqtxVsk8znDHtqZcH+Ad84nVMVwrVmte3VbL1jrh6geawg9/wCv4R8z00+tgeyxtDaskdbfXfc"
    "lehDAVCclMh+UWTzfiJ+mnQiLEioihUUBVVRgKB2AHkNDkqNmrap6VkLAxosAh23du2valmpbNZqOOjoaVOSKJPL1JPcknqSepOiQ1WqGipS"
    "//9k="
)


def render_html_report(payload: dict[str, Any]) -> str:
    title_name = html.escape(str(payload.get("workspace_name") or "Dataset Report"), quote=True)
    embedded_json = _safe_json_for_script(payload)
    return (
        _HTML_TEMPLATE.replace("__REPORT_TITLE__", title_name)
        .replace("__FAVICON_DATA_URI__", _FAVICON_DATA_URI)
        .replace("__MAX_IMAGE_PIXELS__", str(MAX_IMAGE_PIXELS))
        .replace("__EMBEDDED_REPORT_JSON__", embedded_json)
    )


def generate_workspace_html_report(
    workspace: Path,
    *,
    output_path: Path | None = None,
    pre_validation_override: dict[str, Any] | None = None,
    post_validation_override: dict[str, Any] | None = None,
    video_manifest_override: dict[str, Any] | None = None,
) -> Path:
    workspace_root = workspace.expanduser().resolve()
    raw_target = output_path.expanduser() if output_path is not None else workspace_root / "index.html"
    if raw_target.is_symlink():
        raise HtmlReportError(f"Output HTML path must not be a symlink: {raw_target}")
    target_out = raw_target.resolve()
    payload = collect_workspace_data(
        workspace_root,
        relative_to_dir=target_out.parent,
        pre_validation_override=pre_validation_override,
        post_validation_override=post_validation_override,
        video_manifest_override=video_manifest_override,
    )
    _check_not_inside_dataset(raw_target, payload)

    if payload.get("mode") == "batch":
        for child in payload.get("children", []):
            child_ws = Path(child["workspace"])
            child_out = child_ws / "index.html"
            child["parent_batch_report"] = _encode_rel_url_path(_rel_posix(target_out, child_ws))
            _check_not_inside_dataset(child_out, payload)
            try:
                child_out.write_text(render_html_report(child), encoding="utf-8")
            except OSError as error:
                raise HtmlReportError(f"Could not write HTML report {child_out}: {error}") from error

    try:
        target_out.parent.mkdir(parents=True, exist_ok=True)
        target_out.write_text(render_html_report(payload), encoding="utf-8")
    except OSError as error:
        raise HtmlReportError(f"Could not write HTML report {target_out}: {error}") from error
    return target_out


def refresh_workspace_html(
    workspace: Path | None,
    *,
    dataset_root: Path | None = None,
    pre_validation_override: dict[str, Any] | None = None,
    post_validation_override: dict[str, Any] | None = None,
    video_manifest_override: dict[str, Any] | None = None,
    announce: bool = False,
) -> Path | None:
    if workspace is None:
        return None
    try:
        expanded_ws = workspace.expanduser()
        if expanded_ws.is_symlink():
            raise HtmlReportError(f"Workspace path must not be a symlink: {expanded_ws}")
        resolved_ws = expanded_ws.resolve()
        if dataset_root is not None:
            resolved_ds = dataset_root.expanduser().resolve()
            if resolved_ws == resolved_ds or resolved_ds in resolved_ws.parents:
                raise HtmlReportError(
                    f"Workspace {resolved_ws} must be outside the read-only source dataset {resolved_ds}."
                )
        if (
            pre_validation_override is not None
            or post_validation_override is not None
            or video_manifest_override is not None
        ):
            resolved_ws.mkdir(parents=True, exist_ok=True)
        elif not resolved_ws.is_dir():
            return None
        html_path = generate_workspace_html_report(
            resolved_ws,
            pre_validation_override=pre_validation_override,
            post_validation_override=post_validation_override,
            video_manifest_override=video_manifest_override,
        )
        if announce:
            print(f"HTML report: {html_path}")
        return html_path
    except (HtmlReportError, OSError) as error:
        print(f"WARNING: could not refresh HTML report: {error}", file=sys.stderr)
        return None


def _check_image_size(width: int, height: int) -> None:
    if width < 1 or height < 1 or width > MAX_IMAGE_PIXELS // height:
        raise ValueError(f"Image must contain 1-{MAX_IMAGE_PIXELS:,} pixels.")


def decode_image_bytes(data: bytes) -> tuple[Any, dict[str, Any]]:
    """Decode EXR/PNG/JPEG/BMP/WebP bytes into contiguous little-endian float32 RGB."""
    import numpy as np
    import OpenEXR
    from PIL import Image, UnidentifiedImageError

    if data.startswith(EXR_MAGIC):
        with tempfile.TemporaryDirectory(prefix="html-report-exr-") as directory:
            path = Path(directory) / "input.exr"
            path.write_bytes(data)
            with OpenEXR.File(str(path), header_only=True) as header:
                if len(header.parts) != 1:
                    raise ValueError("Multi-part EXR is not supported; export a single RGB part.")
                details = header.header()
                if details.get("type") in (OpenEXR.deepscanline, OpenEXR.deeptile):
                    raise ValueError("Deep EXR is not supported; export a flat RGB image.")
                data_window = details["dataWindow"]
                if hasattr(data_window, "min") and hasattr(data_window, "max"):
                    lower = (int(data_window.min.x), int(data_window.min.y))
                    upper = (int(data_window.max.x), int(data_window.max.y))
                else:
                    low_raw, up_raw = data_window
                    lower = (int(low_raw[0]), int(low_raw[1]))
                    upper = (int(up_raw[0]), int(up_raw[1]))
                width = int(upper[0] - lower[0] + 1)
                height = int(upper[1] - lower[1] + 1)
                _check_image_size(width, height)
            with OpenEXR.File(str(path), separate_channels=True) as source:
                channels = source.channels()
                names = ("R", "G", "B") if all(c in channels for c in "RGB") else ("Y",) * 3
                if not all(c in channels for c in names):
                    raise ValueError("EXR needs R/G/B or Y channels. Available: " + ", ".join(channels))
                planes = [np.asarray(channels[c].pixels) for c in names]
                if any(p.dtype.kind not in "f" or p.ndim != 2 or p.shape != (height, width) for p in planes):
                    raise ValueError(
                        "EXR needs full-resolution HALF/FLOAT channels; deep, subsampled and UINT channels are unsupported."
                    )
                rgb = np.stack(planes, axis=-1).astype("<f4")
                metadata: dict[str, Any] = {
                    "format": "EXR",
                    "linear": True,
                    "origin": [lower[0], lower[1]],
                }
    else:
        try:
            with Image.open(io.BytesIO(data)) as source:
                if source.format not in ("PNG", "JPEG", "BMP", "WEBP"):
                    raise ValueError("Supported formats: EXR, PNG, JPEG, BMP, WebP.")
                _check_image_size(*source.size)
                if (
                    source.format == "PNG"
                    and len(data) >= PNG_MIN_HEADER_BYTES
                    and data[PNG_BIT_DEPTH_OFFSET] == PNG_16BIT_DEPTH
                ):
                    raise ValueError("16-bit PNG is unsupported; use EXR to preserve precision.")
                rgb = np.asarray(source.convert("RGB"), dtype=np.float32) / 255.0
                metadata = {"format": source.format, "linear": False, "origin": [0, 0]}
        except (UnidentifiedImageError, Image.DecompressionBombError) as error:
            raise ValueError("Cannot decode this image. Use EXR, PNG, JPEG, BMP or WebP.") from error

    metadata.update(width=int(rgb.shape[1]), height=int(rgb.shape[0]), channels="RGB")
    return np.ascontiguousarray(rgb, dtype="<f4"), metadata


def pack_image_bytes(data: bytes) -> bytes:
    rgb, metadata = decode_image_bytes(data)
    header = json.dumps(metadata).encode("utf-8")
    return len(header).to_bytes(HEADER_LEN_BYTES, "little") + header + rgb.tobytes()


def _http_authority(value: str | None) -> tuple[str, int] | None:
    if not value or any(c.isspace() for c in value) or value.endswith(":"):
        return None
    try:
        parsed = urlsplit("http://" + value)
        if (
            parsed.netloc != value
            or not parsed.hostname
            or parsed.username is not None
            or parsed.password is not None
            or parsed.path
            or parsed.query
            or parsed.fragment
        ):
            return None
        return parsed.hostname, parsed.port if parsed.port is not None else DEFAULT_HTTP_PORT
    except ValueError:
        return None


def _request_allowed(host: str | None, origin: str | None, local_address: str, port: int) -> bool:
    authority = _http_authority(host)
    allowed_hosts = {local_address}
    if IPv4Address(local_address).is_loopback:
        allowed_hosts.add("localhost")
    if authority is None or authority[0] not in allowed_hosts or authority[1] != port:
        return False
    if origin is not None:
        if not origin.startswith("http://") or _http_authority(origin[7:]) != authority:
            return False
    return True


class _ReportServerHandler(BaseHTTPRequestHandler):
    def __init__(self, *args: Any, workspace_root: Path, payload: dict[str, Any], **kwargs: Any) -> None:
        self.workspace_root = workspace_root
        self.payload = payload
        self._send_body = True
        self.variant_exr_dirs: dict[str, Path] = {}
        self.child_variant_exr_dirs: dict[tuple[str, str], Path] = {}
        def _register_exr_dirs(
            target_map: dict[Any, Path],
            report_payload: dict[str, Any],
            key_fn: Any,
        ) -> None:
            for variant in report_payload.get("variants", []) or []:
                vid = variant.get("variant_id")
                exr_dir_str = variant.get("resolved_exr_dir")
                if isinstance(vid, str) and isinstance(exr_dir_str, str):
                    exr_dir = Path(exr_dir_str)
                    if _safe_within(exr_dir, workspace_root) and exr_dir.is_dir():
                        target_map[key_fn(vid)] = exr_dir
            ds_raw = report_payload.get("dataset")
            ds_root = Path(ds_raw).expanduser().resolve() if isinstance(ds_raw, str) and ds_raw else None
            allowed_refs = {"__ref_ground_truth__", "__ref_dataset_result__"}
            if ds_root and ds_root.is_dir():
                for ref_v in report_payload.get("reference_variants", []) or []:
                    vid = ref_v.get("variant_id")
                    exr_dir_str = ref_v.get("resolved_exr_dir")
                    if isinstance(vid, str) and vid in allowed_refs and isinstance(exr_dir_str, str):
                        raw_dir = Path(exr_dir_str).expanduser()
                        if _has_symlink_component(raw_dir, ds_root):
                            continue
                        exr_dir = raw_dir.resolve()
                        if _safe_within(exr_dir, ds_root) and exr_dir.is_dir():
                            map_key = key_fn(vid)
                            if map_key not in target_map:
                                target_map[map_key] = exr_dir

        _register_exr_dirs(self.variant_exr_dirs, payload, lambda vid: vid)
        self.child_payloads: dict[str, dict[str, Any]] = {}
        for child in payload.get("children", []) or []:
            if not isinstance(child, dict):
                continue
            child_name = child.get("workspace_name")
            if not isinstance(child_name, str) or not child_name:
                continue
            self.child_payloads[child_name] = child
            _register_exr_dirs(self.child_variant_exr_dirs, child, lambda vid, cn=child_name: (cn, vid))
        super().__init__(*args, **kwargs)

    def log_message(self, format: str, *args: Any) -> None:  # noqa: A002
        return

    def respond(self, status: int, data: bytes, mime: str) -> None:
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header(
            "Content-Security-Policy",
            "default-src 'self'; img-src 'self' blob: data:; media-src 'self' blob: data:; "
            "style-src 'self' 'unsafe-inline'; script-src 'self' 'unsafe-inline' blob:; "
            "worker-src 'self' blob:; connect-src 'self'; frame-ancestors 'none'",
        )
        self.end_headers()
        if not self._send_body:
            return
        try:
            self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def respond_file(self, path: Path, mime: str) -> None:
        try:
            file_size = path.stat().st_size
            if file_size > MAX_UPLOAD_BYTES:
                self.json_error("Static file exceeds the 256 MiB limit.", 413)
                return
            start = 0
            end = file_size - 1
            status = 200
            range_header = self.headers.get("Range")
            if range_header and range_header.startswith("bytes=") and file_size > 0:
                range_spec = range_header[6:].split(",", 1)[0].strip()
                if "-" in range_spec:
                    raw_start, raw_end = range_spec.split("-", 1)
                    try:
                        if raw_start == "":
                            suffix_len = int(raw_end)
                            if suffix_len > 0:
                                start = max(0, file_size - suffix_len)
                                status = 206
                        else:
                            parsed_start = int(raw_start)
                            parsed_end = int(raw_end) if raw_end else file_size - 1
                            if 0 <= parsed_start <= parsed_end < file_size:
                                start = parsed_start
                                end = parsed_end
                                status = 206
                            elif parsed_start >= file_size:
                                self.send_response(416)
                                self.send_header("Content-Range", f"bytes */{file_size}")
                                self.end_headers()
                                return
                    except ValueError:
                        pass
            length = max(0, end - start + 1) if file_size > 0 else 0
            self.send_response(status)
            self.send_header("Content-Type", mime)
            self.send_header("Content-Length", str(length))
            self.send_header("Accept-Ranges", "bytes")
            if status == 206:
                self.send_header("Content-Range", f"bytes {start}-{end}/{file_size}")
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            if mime == "image/svg+xml":
                self.send_header(
                    "Content-Security-Policy",
                    "default-src 'none'; style-src 'unsafe-inline'; sandbox",
                )
            else:
                self.send_header(
                    "Content-Security-Policy",
                    "default-src 'self'; img-src 'self' blob: data:; media-src 'self' blob: data:; "
                    "style-src 'self' 'unsafe-inline'; script-src 'self' 'unsafe-inline' blob:; "
                    "worker-src 'self' blob:; connect-src 'self'; frame-ancestors 'none'",
                )
            self.end_headers()
            if not self._send_body or length == 0:
                return
            with path.open("rb") as handle:
                handle.seek(start, os.SEEK_SET)
                remaining = length
                while remaining > 0:
                    chunk = handle.read(min(STREAM_CHUNK_BYTES, remaining))
                    if not chunk:
                        break
                    self.wfile.write(chunk)
                    remaining -= len(chunk)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except OSError as error:
            self.json_error(str(error), 500)

    def json_error(self, message: str, status: int = 400) -> None:
        self.respond(status, json.dumps({"error": message}).encode("utf-8"), "application/json")

    def allowed_request(self) -> bool:
        hosts = self.headers.get_all("Host", [])
        origins = self.headers.get_all("Origin", [])
        if (
            len(hosts) != 1
            or len(origins) > 1
            or not _request_allowed(
                hosts[0],
                origins[0] if origins else None,
                self.connection.getsockname()[0],
                self.server.server_port,
            )
        ):
            self.json_error("Use the server IP and port; only same-origin requests are allowed.", 403)
            return False
        return True

    def do_HEAD(self) -> None:
        self._send_body = False
        try:
            self.do_GET()
        finally:
            self._send_body = True

    def do_GET(self) -> None:
        if not self.allowed_request():
            return
        parsed = urlsplit(self.path)
        route = unquote(parsed.path)
        if route in ("/", "/index.html"):
            root_index = self.workspace_root / "index.html"
            if _is_valid_workspace_file(root_index, self.workspace_root):
                self.respond_file(root_index, "text/html; charset=utf-8")
                return
            html_bytes = render_html_report(self.payload).encode("utf-8")
            self.respond(200, html_bytes, "text/html; charset=utf-8")
            return
        if route == "/api/status":
            params = parse_qs(parsed.query)
            ws_name = (params.get("workspace") or [""])[0]
            if ws_name and any(cname == ws_name for cname, _ in self.child_variant_exr_dirs):
                variants = [vid for (cname, vid) in self.child_variant_exr_dirs if cname == ws_name]
            else:
                variants = list(self.variant_exr_dirs.keys())
            self.respond(
                200,
                json.dumps({"server": True, "variants": variants}).encode("utf-8"),
                "application/json",
            )
            return
        if route == "/api/frame":
            params = parse_qs(parsed.query)
            ws_name = (params.get("workspace") or [""])[0]
            variant_id = (params.get("variant") or [""])[0]
            frame_name = (params.get("frame") or [""])[0]
            exr_dir = (
                self.child_variant_exr_dirs.get((ws_name, variant_id))
                if ws_name
                else None
            ) or self.variant_exr_dirs.get(variant_id)
            if exr_dir is None:
                self.json_error(f"Unknown or unavailable variant EXR directory: {variant_id}", 404)
                return
            if not frame_name or not SAFE_FILENAME_RE.match(frame_name) or Path(frame_name).name != frame_name:
                self.json_error("Invalid frame filename.", 400)
                return
            frame_path = exr_dir / frame_name
            if not _safe_within(frame_path, exr_dir) or not frame_path.is_file() or frame_path.is_symlink():
                self.json_error(f"Frame does not exist: {frame_name}", 404)
                return
            try:
                if frame_path.stat().st_size > MAX_UPLOAD_BYTES:
                    raise ValueError("Frame file exceeds the 256 MiB limit.")
                self.respond(200, pack_image_bytes(frame_path.read_bytes()), "application/octet-stream")
            except (OSError, ValueError, RuntimeError) as error:
                self.json_error(str(error), 400)
            return
        rel_req = route.lstrip("/")
        if rel_req:
            parts = Path(rel_req).parts
            if parts and all(part not in ("", ".", "..") for part in parts):
                if len(parts) == 1 and parts[0] in self.child_payloads:
                    child_index = self.workspace_root / parts[0] / "index.html"
                    if _is_valid_workspace_file(child_index, self.workspace_root):
                        self.respond_file(child_index, "text/html; charset=utf-8")
                        return
                    html_bytes = render_html_report(self.child_payloads[parts[0]]).encode("utf-8")
                    self.respond(200, html_bytes, "text/html; charset=utf-8")
                    return
                if len(parts) == 2 and parts[0] in self.child_payloads and parts[1] == "index.html":
                    child_index = self.workspace_root / parts[0] / "index.html"
                    if _is_valid_workspace_file(child_index, self.workspace_root):
                        self.respond_file(child_index, "text/html; charset=utf-8")
                        return
                    html_bytes = render_html_report(self.child_payloads[parts[0]]).encode("utf-8")
                    self.respond(200, html_bytes, "text/html; charset=utf-8")
                    return
                candidate = self.workspace_root.joinpath(*parts)
                if not _has_symlink_component(candidate, self.workspace_root):
                    target = candidate.resolve()
                    if _safe_within(target, self.workspace_root):
                        mime_map = {
                            ".mp4": "video/mp4",
                            ".exr": "application/octet-stream",
                            ".png": "image/png",
                            ".svg": "image/svg+xml",
                            ".jpg": "image/jpeg",
                            ".jpeg": "image/jpeg",
                            ".bmp": "image/bmp",
                            ".webp": "image/webp",
                            ".html": "text/html; charset=utf-8",
                        }
                        if target.is_dir():
                            entries = []
                            for item in sorted(target.iterdir(), key=lambda p: (not p.is_dir(), p.name)):
                                if item.is_symlink():
                                    continue
                                if not item.is_dir() and item.suffix.lower() not in mime_map:
                                    continue
                                href = quote(item.name) + ("/" if item.is_dir() else "")
                                name = f"{item.name}/" if item.is_dir() else item.name
                                entries.append(
                                    f'<li><a href="{html.escape(href, quote=True)}">{html.escape(name)}</a></li>'
                                )
                            listing = f"<!doctype html><html><body><ul>{''.join(entries)}</ul></body></html>".encode("utf-8")
                            self.respond(200, listing, "text/html; charset=utf-8")
                            return
                        if target.is_file():
                            suffix = target.suffix.lower()
                            if suffix in mime_map:
                                self.respond_file(target, mime_map[suffix])
                                return
        self.json_error("Not found.", 404)

    def do_POST(self) -> None:
        if not self.allowed_request():
            return
        if urlsplit(self.path).path != "/api/decode":
            self.json_error("Not found.", 404)
            return
        try:
            size = int(self.headers.get("Content-Length", "0"))
            if size <= 0 or size > MAX_UPLOAD_BYTES:
                raise ValueError("Image file must be between 1 byte and 256 MiB.")
            data = self.rfile.read(size)
            if len(data) != size:
                raise ValueError("Incomplete upload.")
            self.respond(200, pack_image_bytes(data), "application/octet-stream")
        except (OSError, ValueError, RuntimeError) as error:
            self.json_error(str(error), 400)


def serve_workspace_report(
    workspace: Path,
    *,
    host: str = "127.0.0.1",
    port: int = DEFAULT_SERVER_PORT,
    open_browser: bool = True,
) -> None:
    if not MIN_TCP_PORT <= port <= MAX_TCP_PORT:
        raise HtmlReportError(f"Port must be between {MIN_TCP_PORT} and {MAX_TCP_PORT}.")
    workspace_root = workspace.expanduser().resolve()
    report_path = generate_workspace_html_report(workspace_root)
    payload = collect_workspace_data(workspace_root)
    try:
        server = ThreadingHTTPServer(
            (host, port),
            partial(_ReportServerHandler, workspace_root=workspace_root, payload=payload),
        )
    except OSError as error:
        raise HtmlReportError(f"Cannot start server on {host}:{port}: {error}") from error

    server.daemon_threads = True
    browser_host = "127.0.0.1" if host == "0.0.0.0" else host
    url = f"http://{browser_host}:{server.server_port}"
    print(f"HTML Report written to: {report_path}", flush=True)
    print(f"Interactive Report Server: {url} (Listening on {host}:{server.server_port})", flush=True)
    print("Press Ctrl+C to stop.", flush=True)
    if open_browser:
        webbrowser.open(url)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


_HTML_TEMPLATE = r"""<!doctype html>
<html lang="en">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>__REPORT_TITLE__ · Dataset Validation &amp; Replay Report</title>
  <link rel="icon" type="image/jpeg" href="__FAVICON_DATA_URI__">
  <style>
    :root {
      color-scheme: light;
      font-family: Inter, -apple-system, BlinkMacSystemFont, "Segoe UI", "Microsoft YaHei", sans-serif;
      color: #111827;
      background: #f5f6f8;
      font-size: 14px;
      --bg-page: #f5f6f8;
      --bg-card: #ffffff;
      --bg-header: #fcfcfd;
      --bg-elevated: #ffffff;
      --bg-subtle: #f3f4f6;
      --line: #e6e8ec;
      --line-strong: #d4d8df;
      --border: #e6e8ec;
      --text: #111827;
      --text-secondary: #374151;
      --muted: #6b7280;
      --ink-btn: #18181b;
      --ink-btn-hover: #27272a;
      --accent: #2558d9;
      --accent-bg: #f4f7ff;
      --accent-border: #d6e2ff;
      --slot-a: #1e40af;
      --slot-a-bg: #f1f5fe;
      --slot-a-border: #d0defa;
      --slot-b: #0f766e;
      --slot-b-bg: #f0f9f8;
      --slot-b-border: #c5e6e2;
      --pass: #15803d;
      --pass-bg: #f5fbf7;
      --pass-border: #d4ecd9;
      --warn: #a16207;
      --warn-bg: #fefcf5;
      --warn-border: #f0dfa8;
      --fail: #b91c1c;
      --fail-bg: #fef7f7;
      --fail-border: #f5cccc;
      --diff-col-bg: #f8fafc;
      --diff-col-border: #cbd5e1;
    }
    * { box-sizing: border-box; }
    body {
      margin: 0; padding: 0; background: var(--bg-page); color: var(--text); line-height: 1.55;
      -webkit-font-smoothing: antialiased;
    }
    a { color: var(--text); text-decoration: underline; text-decoration-color: var(--line-strong); text-underline-offset: 3px; }
    a:hover { color: var(--accent); text-decoration-color: var(--accent); }
    code, pre { font-family: ui-monospace, SFMono-Regular, Menlo, Monaco, Consolas, monospace; font-size: 12.5px; }
    button:focus-visible, select:focus-visible, input:focus-visible, a:focus-visible, summary:focus-visible {
      outline: 2px solid var(--accent); outline-offset: 2px;
    }
    header.top-bar {
      position: sticky; top: 0; z-index: 30;
      min-height: 54px; padding: 8px 24px;
      display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: 8px 16px;
      background: rgba(255, 255, 255, 0.94); backdrop-filter: blur(10px);
      border-bottom: 1px solid var(--line);
    }
    .brand { display: flex; align-items: center; gap: 10px; min-width: 0; flex: 1 1 320px; }
    .btn-back-batch {
      display: inline-flex; align-items: center; gap: 5px;
      height: 29px; padding: 0 10px; border-radius: 6px;
      background: #ffffff; color: var(--text-secondary) !important;
      border: 1px solid var(--line-strong); font-size: 12px; font-weight: 550;
      text-decoration: none !important; white-space: nowrap; flex-shrink: 0;
    }
    .btn-back-batch:hover {
      background: var(--bg-subtle); color: var(--text) !important; border-color: #9ca3af;
    }
    .brand-mark {
      width: 26px; height: 26px; border-radius: 6px;
      border: 1px solid var(--line);
      object-fit: cover; flex-shrink: 0; display: block;
    }
    .brand h1 {
      font-size: 14.5px; margin: 0; font-weight: 600; letter-spacing: -0.015em; color: var(--text);
      white-space: nowrap; overflow: hidden; text-overflow: ellipsis; min-width: 0;
    }
    .brand-sub { color: var(--muted); font-size: 12.5px; }
    .nav-tabs {
      display: flex; flex-wrap: nowrap; overflow-x: auto; scrollbar-width: none;
      gap: 2px; align-items: center; max-width: 100%;
    }
    .nav-tabs::-webkit-scrollbar { display: none; }
    .nav-tab {
      height: 30px; padding: 0 10px; border-radius: 6px;
      border: 1px solid transparent; background: transparent; color: var(--muted);
      font-size: 12.5px; font-weight: 500; white-space: nowrap; flex-shrink: 0;
      cursor: pointer; display: inline-flex; align-items: center; gap: 6px;
      transition: color 0.12s ease, background 0.12s ease;
    }
    .nav-tab:hover { color: var(--text); background: var(--bg-subtle); }
    .nav-tab.active { color: var(--text); font-weight: 600; background: var(--bg-subtle); border-color: var(--line); }
    main { max-width: 1480px; margin: 0 auto; padding: 22px 28px 56px; display: flex; flex-direction: column; gap: 18px; }
    .card {
      background: var(--bg-card); border: 1px solid var(--line);
      border-radius: 10px; overflow: hidden;
      box-shadow: 0 1px 2px rgba(17, 24, 39, 0.03);
      scroll-margin-top: 74px;
    }
    .card-header {
      padding: 14px 20px; border-bottom: 1px solid var(--line);
      display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: 12px;
      background: var(--bg-header);
    }
    .card-header h2 {
      margin: 0; font-size: 15px; font-weight: 600; letter-spacing: -0.01em;
      display: flex; align-items: center; gap: 9px; color: var(--text);
    }
    .card-body { padding: 18px 20px; }
    .badge {
      display: inline-flex; align-items: center; gap: 6px; flex-shrink: 0;
      font-size: 11.5px; font-weight: 550; line-height: 1.4; padding: 2px 8px; border-radius: 5px;
      border: 1px solid var(--line); background: var(--bg-subtle); color: var(--text-secondary);
      font-variant-numeric: tabular-nums; white-space: nowrap;
    }
    .badge.pass::before, .badge.confirmed::before,
    .badge.warn::before, .badge.partially_confirmed::before, .badge.warning::before,
    .badge.fail::before, .badge.error::before {
      content: ""; width: 6px; height: 6px; border-radius: 50%; flex-shrink: 0;
    }
    .badge.pass, .badge.confirmed { color: #166534; background: var(--pass-bg); border-color: var(--pass-border); }
    .badge.pass::before, .badge.confirmed::before { background: #16a34a; }
    .badge.warn, .badge.partially_confirmed, .badge.warning { color: #92400e; background: var(--warn-bg); border-color: var(--warn-border); }
    .badge.warn::before, .badge.partially_confirmed::before, .badge.warning::before { background: #d97706; }
    .badge.fail, .badge.error { color: #991b1b; background: var(--fail-bg); border-color: var(--fail-border); }
    .badge.fail::before, .badge.error::before { background: #dc2626; }
    .badge.fatal { color: #ffffff; background: #991b1b; border-color: #991b1b; }
    .badge.accent { color: var(--text-secondary); background: var(--bg-subtle); border-color: var(--line); }
    .pipeline-grid {
      display: grid; grid-template-columns: repeat(4, minmax(0, 1fr)); gap: 12px;
    }
    .stage-card {
      padding: 14px 16px; border-radius: 8px; border: 1px solid var(--line);
      background: #fafbfc; display: flex; flex-direction: column; gap: 6px; min-width: 0;
    }
    .stage-card .stage-top { display: flex; align-items: flex-start; justify-content: space-between; gap: 8px; min-width: 0; }
    .stage-card .stage-name { font-size: 13px; color: var(--text); font-weight: 600; min-width: 0; overflow-wrap: anywhere; }
    .stage-card .stage-detail { font-size: 12.5px; color: var(--muted); line-height: 1.45; }
    .dataset-root-bar {
      display: flex; flex-wrap: wrap; align-items: center; gap: 8px;
      margin-bottom: 14px; font-size: 12.5px; color: var(--muted);
    }
    .dataset-root-bar code {
      color: var(--text-secondary); background: var(--bg-subtle); padding: 3px 8px;
      border-radius: 5px; border: 1px solid var(--line);
      overflow-wrap: anywhere; word-break: break-word;
    }

    /* Variant & Frame Selector Bar */
    .compare-selector-bar {
      display: flex; flex-direction: column; gap: 10px;
      padding: 14px 20px; background: #fafbfc; border-bottom: 1px solid var(--line);
    }
    .ab-selector-grid {
      display: grid; grid-template-columns: minmax(0, 1fr) auto minmax(0, 1fr);
      gap: 12px; align-items: stretch;
    }
    .slot-card {
      display: flex; flex-direction: column; gap: 8px; min-width: 0;
      background: #ffffff; padding: 11px 13px; border-radius: 8px; border: 1px solid var(--line);
      box-shadow: none;
    }
    .slot-card.slot-card-a { border-left: 3px solid var(--slot-a); }
    .slot-card.slot-card-b { border-left: 3px solid var(--slot-b); }
    .slot-picker {
      display: flex; align-items: center; gap: 8px; min-width: 0;
    }
    .slot-tag {
      font: 650 12px ui-monospace, monospace; width: 24px; height: 24px;
      border-radius: 5px; display: grid; place-items: center; flex-shrink: 0;
    }
    .slot-tag.slot-a { background: var(--slot-a-bg); color: var(--slot-a); border: 1px solid var(--slot-a-border); }
    .slot-tag.slot-b { background: var(--slot-b-bg); color: var(--slot-b); border: 1px solid var(--slot-b-border); }
    .slot-tag.slot-diff { background: var(--fail-bg); color: var(--fail); border: 1px solid var(--fail-border); }
    .slot-role-label { font-size: 12px; font-weight: 550; color: var(--muted); white-space: nowrap; }
    .slot-picker select { flex: 1; min-width: 0; height: 31px; font-family: ui-monospace, monospace; font-size: 12.5px; font-weight: 550; }
    .slot-diff-params {
      display: flex; flex-wrap: wrap; align-items: center; gap: 6px 8px; min-height: 24px;
      font-size: 12px; color: var(--muted);
    }
    .slot-video-meta {
      display: inline-flex; flex-wrap: wrap; align-items: center; gap: 4px;
      font-size: 12px; color: var(--muted);
    }
    .slot-param-chip {
      display: inline-flex; align-items: center; gap: 5px;
      padding: 2px 8px; border-radius: 5px; font-family: ui-monospace, monospace; font-size: 12px;
      font-weight: 550; background: var(--bg-subtle); color: var(--text); border: 1px solid var(--line);
    }
    .slot-param-chip.chip-a,
    .slot-param-chip.chip-b {
      background: var(--bg-subtle); color: var(--text); border-color: var(--line);
    }
    .frame-picker-group {
      display: flex; flex-wrap: wrap; align-items: center; gap: 6px 8px;
      background: #ffffff; padding: 6px 12px; border-radius: 7px; border: 1px solid var(--line);
    }
    .frame-picker-group input[type=number] { width: 68px; text-align: center; font-family: ui-monospace, monospace; height: 28px; }
    .frame-picker-group input[type=range] { flex: 1; min-width: 90px; accent-color: var(--ink-btn); cursor: pointer; }
    .mode-switch { display: inline-flex; background: var(--bg-subtle); border: 1px solid var(--line); border-radius: 7px; padding: 2px; gap: 2px; }
    .mode-btn {
      height: 28px; padding: 0 11px; border: none; border-radius: 5px;
      background: transparent; color: var(--muted); font-size: 12.5px; font-weight: 500; cursor: pointer;
    }
    .mode-btn:hover { color: var(--text); background: transparent; }
    .mode-btn.active { background: #ffffff; color: var(--text); font-weight: 600; box-shadow: 0 1px 2px rgba(17, 24, 39, 0.08); }

    /* Controls & Inputs */
    input[type=number], input[type=text], select, button, .file-button {
      height: 31px; border: 1px solid var(--line-strong); border-radius: 6px;
      background: #ffffff; color: var(--text); padding: 0 10px; font-size: 12.5px; font-family: inherit;
      transition: background 0.12s ease, border-color 0.12s ease, color 0.12s ease;
    }
    button, .file-button, select { cursor: pointer; }
    button:hover:not(:disabled), .file-button:hover { background: var(--bg-subtle); border-color: #9ca3af; }
    button.btn-primary { background: var(--ink-btn); color: #ffffff; border-color: var(--ink-btn); font-weight: 550; }
    button.btn-primary:hover:not(:disabled) { background: var(--ink-btn-hover); border-color: var(--ink-btn-hover); }
    button:disabled { opacity: 0.42; cursor: default; }
    .btn-sm { height: 27px; padding: 0 9px; font-size: 12px; }

    /* Image Compare Toolbar & 3-Panel View */
    .ic-toolbar {
      display: flex; flex-wrap: wrap; gap: 14px; align-items: flex-end;
      padding: 12px 20px; border-bottom: 1px solid var(--line); background: #ffffff;
    }
    .ic-control { display: flex; flex-direction: column; gap: 5px; font-size: 12px; color: var(--muted); font-weight: 550; }
    .ic-threshold { min-width: 220px; flex: 1; max-width: 320px; }
    .ic-threshold-inputs { display: flex; gap: 8px; align-items: center; }
    .ic-threshold-inputs input[type=number] { width: 88px; font-family: ui-monospace, monospace; }
    .ic-threshold-inputs input[type=range] { flex: 1; accent-color: var(--ink-btn); }
    .ic-check { height: 31px; display: flex; align-items: center; gap: 6px; white-space: nowrap; color: var(--text-secondary); cursor: pointer; font-weight: 500; }
    .ic-zoom-group { display: flex; align-items: center; gap: 7px; }
    .ic-zoom-slider { width: 120px; accent-color: var(--ink-btn); cursor: ew-resize; }
    .ic-zoom-readout { min-width: 48px; text-align: right; font: 12.5px ui-monospace, monospace; color: var(--text); }
    .ic-summary {
      display: flex; flex-wrap: wrap; align-items: center; gap: 24px;
      padding: 11px 20px; border-bottom: 1px solid var(--line); background: #fafbfc;
    }
    .ic-summary > div { display: flex; flex-direction: column; gap: 2px; min-width: 95px; }
    .ic-summary span { color: var(--muted); font-size: 11.5px; }
    .ic-summary strong { font-size: 16.5px; font-weight: 600; font-variant-numeric: tabular-nums; color: var(--text); }
    #ic-changed { color: var(--fail); }
    #ic-status { margin-left: auto; font-size: 12.5px; color: var(--muted); }
    .ic-message {
      border: 1px solid var(--fail-border); background: var(--fail-bg); color: var(--fail);
      padding: 10px 14px; margin: 12px 20px 0; border-radius: 6px; font-size: 13px;
    }
    .ic-panels {
      display: grid; grid-template-columns: repeat(3, minmax(0, 1fr)); gap: 12px; padding: 14px 20px;
      background: #fafbfc;
    }
    .ic-panel {
      min-width: 0; border: 1px solid var(--line); border-radius: 8px;
      overflow: hidden; background: #ffffff;
    }
    .ic-panel.dragover { border-color: var(--accent); box-shadow: 0 0 0 2px rgba(37, 88, 217, 0.16); }
    .ic-panel-header {
      height: 54px; display: flex; align-items: center; gap: 10px; padding: 8px 12px;
      border-bottom: 1px solid var(--line); background: #ffffff;
    }
    .ic-file-info { min-width: 0; flex: 1; display: flex; flex-direction: column; gap: 2px; }
    .ic-file-info strong { font-size: 12.5px; overflow: hidden; white-space: nowrap; text-overflow: ellipsis; color: var(--text); }
    .ic-file-info span { font-size: 11.5px; color: var(--muted); overflow: hidden; white-space: nowrap; text-overflow: ellipsis; }
    .ic-viewport {
      height: clamp(320px, 50vh, 640px); overflow: auto; position: relative;
      background-color: #e5e7eb;
      background-image:
        linear-gradient(45deg, #d8dce2 25%, transparent 25%),
        linear-gradient(-45deg, #d8dce2 25%, transparent 25%),
        linear-gradient(45deg, transparent 75%, #d8dce2 75%),
        linear-gradient(-45deg, transparent 75%, #d8dce2 75%);
      background-size: 20px 20px;
      background-position: 0 0, 0 10px, 10px -10px, -10px 0;
    }
    .ic-viewport canvas { display: block; image-rendering: pixelated; }
    .ic-empty {
      position: absolute; inset: 0; display: flex; flex-direction: column;
      align-items: center; justify-content: center; color: var(--muted);
      background: rgba(250, 251, 252, 0.92); pointer-events: none; text-align: center; padding: 16px;
    }
    .ic-crosshair {
      position: absolute; border: 1.5px solid #ffffff; box-shadow: 0 0 0 1px #111827; pointer-events: none;
    }
    .ic-inspector {
      margin: 0 20px 16px; border: 1px solid var(--line); border-radius: 8px;
      background: #ffffff; padding: 12px 16px;
    }
    .ic-probe-title { display: flex; gap: 14px; align-items: center; font-weight: 600; font-size: 13px; }
    .ic-probe-title span { color: var(--muted); font-weight: 400; font-size: 12.5px; }
    .ic-values {
      display: grid; grid-template-columns: 1fr 1fr 1fr 0.7fr; gap: 14px; margin-top: 10px;
    }
    .ic-values > div { display: flex; flex-direction: column; gap: 4px; }
    .ic-values span { font-size: 11.5px; color: var(--muted); }

    /* Split-Screen Wipe Slider & Sync Video Viewport */
    .wipe-toolbar {
      display: flex; flex-wrap: wrap; align-items: center; gap: 10px 14px;
      padding: 10px 20px; border-bottom: 1px solid var(--line); background: #ffffff;
    }
    .wipe-toolbar input[type=range] { accent-color: var(--ink-btn); }
    .wipe-stage-wrap { position: relative; padding: 14px 20px 18px; background: #fafbfc; }
    .wipe-viewport {
      position: relative; width: 100%; height: clamp(360px, 58vh, 720px);
      background-color: #e5e7eb;
      background-image:
        linear-gradient(45deg, #d8dce2 25%, transparent 25%),
        linear-gradient(-45deg, #d8dce2 25%, transparent 25%),
        linear-gradient(45deg, transparent 75%, #d8dce2 75%),
        linear-gradient(-45deg, transparent 75%, #d8dce2 75%);
      background-size: 20px 20px;
      background-position: 0 0, 0 10px, 10px -10px, -10px 0;
      border: 1px solid var(--line-strong); border-radius: 8px;
      overflow: hidden; user-select: none; cursor: grab;
    }
    .wipe-viewport.panning { cursor: grabbing; }
    .wipe-decoder-video {
      position: absolute; left: 20px; top: 16px; width: 2px; height: 2px;
      opacity: 0.01; pointer-events: none; z-index: 20;
    }
    .wipe-canvas {
      position: absolute; inset: 0; width: 100%; height: 100%;
      display: block; pointer-events: none; z-index: 2;
    }
    .wipe-divider {
      position: absolute; top: 0; bottom: 0; width: 16px; background: transparent;
      cursor: ew-resize; z-index: 10; transform: translateX(-50%);
    }
    .wipe-divider::before {
      content: ''; position: absolute; top: 0; bottom: 0; left: 50%; width: 1.5px;
      transform: translateX(-50%); background: rgba(24, 24, 27, 0.85);
      box-shadow: 0 0 0 0.5px rgba(255, 255, 255, 0.85);
    }
    .wipe-handle {
      position: absolute; bottom: 10px; left: 50%; transform: translateX(-50%);
      height: 22px; padding: 0 8px; border-radius: 999px;
      background: rgba(24, 24, 27, 0.72); border: 1px solid rgba(255, 255, 255, 0.75); color: #ffffff;
      display: inline-flex; align-items: center; justify-content: center; font-size: 11px; font-weight: 600;
      backdrop-filter: blur(4px); opacity: 0.85; transition: opacity 0.15s ease, background 0.15s ease;
    }
    .wipe-divider:hover .wipe-handle { opacity: 1; background: #18181b; }
    .wipe-corner-label {
      position: absolute; top: 12px;
      max-width: calc(50% - 20px); overflow: hidden; text-overflow: ellipsis; white-space: nowrap;
      padding: 4px 10px; border-radius: 6px;
      background: rgba(255, 255, 255, 0.94); border: 1px solid var(--line-strong);
      font: 550 12px ui-monospace, monospace; color: var(--text); z-index: 12; pointer-events: none;
      box-shadow: 0 1px 3px rgba(17, 24, 39, 0.08);
    }
    .wipe-corner-label.left { left: 12px; border-left: 3px solid var(--slot-a); }
    .wipe-corner-label.right { right: 12px; border-right: 3px solid var(--slot-b); }
    .sbs-grid {
      display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); gap: 12px;
    }
    .sbs-box {
      background: #ffffff; border: 1px solid var(--line); border-radius: 8px; overflow: hidden;
      display: flex; flex-direction: column;
    }
    .sbs-box-head {
      padding: 8px 12px; background: #ffffff; border-bottom: 1px solid var(--line);
      display: flex; align-items: center; justify-content: space-between; font-size: 12.5px;
    }
    .sbs-box video, .sbs-box canvas { width: 100%; max-height: 52vh; background: #111827; display: block; }
    .sbs-canvas { aspect-ratio: 16 / 9; }

    /* Tables */
    .table-wrap { overflow-x: auto; }
    table.data-table {
      width: 100%; border-collapse: collapse; font-size: 13px; text-align: left;
    }
    table.data-table th, table.data-table td {
      padding: 10px 12px; border-bottom: 1px solid var(--line); white-space: nowrap;
    }
    table.data-table th {
      background: #fafbfc; color: var(--muted); font-weight: 600; font-size: 12px; letter-spacing: 0.01em;
    }
    table.data-table tbody tr:hover td { background: #fafbfc; }
    table.data-table th.diff-col {
      background: #f3f4f6; color: var(--text); border-bottom: 2px solid #4b5563;
    }
    table.data-table td.diff-col {
      background: #f9fafb; font-weight: 600; color: var(--text);
    }
    table.data-table tr.selected-a td { background: var(--slot-a-bg); }
    table.data-table tr.selected-b td { background: var(--slot-b-bg); }
    table.data-table.val-table th,
    table.data-table.val-table td { vertical-align: top; }
    table.data-table.val-table td.val-col-item {
      white-space: normal; font-weight: 600; color: var(--text); min-width: 140px; width: 18%;
    }
    table.data-table.val-table td.val-col-conclusion,
    table.data-table.val-table td.val-col-config {
      white-space: normal; color: var(--text-secondary); line-height: 1.55;
      overflow-wrap: anywhere; word-break: break-word;
    }
    table.data-table.val-table td.val-col-conclusion { min-width: 260px; width: 46%; }
    table.data-table.val-table td.val-col-config { min-width: 170px; width: 24%; }
    table.data-table.val-table td.val-col-config .badge {
      white-space: normal; text-align: left; max-width: 100%; line-height: 1.4;
    }

    /* Summary Cards (used in Batch Mode) & Collapsible Optical Flow PSNR */
    .cascade-grid {
      display: grid; grid-template-columns: repeat(auto-fit, minmax(280px, 1fr)); gap: 14px;
    }
    .param-card {
      padding: 14px 16px; border-radius: 8px; border: 1px solid var(--line); background: #fafbfc;
      display: flex; flex-direction: column; gap: 10px; min-width: 0; overflow: hidden;
    }
    .param-card-top {
      display: flex; align-items: flex-start; justify-content: space-between; gap: 10px; min-width: 0;
      padding-bottom: 8px; border-bottom: 1px solid var(--line);
    }
    .param-card-title {
      font-family: ui-monospace, monospace; font-weight: 600; font-size: 13px; color: var(--text);
      min-width: 0; flex: 1 1 auto; overflow-wrap: anywhere; word-break: break-word; line-height: 1.35;
    }
    .param-card-path {
      display: flex; align-items: baseline; gap: 8px; min-width: 0;
      background: #ffffff; border: 1px solid var(--line); border-radius: 6px; padding: 6px 9px;
      font-size: 12px; line-height: 1.4;
    }
    .param-card-path .param-path-label {
      font-size: 11px; font-weight: 600; text-transform: uppercase; letter-spacing: 0.3px;
      color: var(--muted); flex-shrink: 0;
    }
    .param-card-path code {
      font-size: 11.5px; color: var(--text-secondary); overflow-wrap: anywhere; word-break: break-all;
    }
    .param-card-grid {
      display: flex; flex-direction: column;
      background: #ffffff; border: 1px solid var(--line); border-radius: 6px; overflow: hidden;
    }
    .param-item {
      display: flex; align-items: flex-start; justify-content: space-between; gap: 10px;
      padding: 6px 10px; border-bottom: 1px solid var(--line);
      font-size: 12px; min-width: 0;
    }
    .param-item:last-child { border-bottom: none; }
    .param-item-label {
      color: var(--text-secondary); font-weight: 600; white-space: nowrap; flex-shrink: 0;
      padding-top: 1px;
    }
    .param-item-val {
      display: flex; flex-wrap: wrap; align-items: center; justify-content: flex-end;
      gap: 4px 6px; min-width: 0; text-align: right; color: var(--text);
    }
    .param-item-detail {
      color: var(--muted); font-size: 11.5px; line-height: 1.35;
      overflow-wrap: anywhere;
    }
    .param-item-val code { color: var(--text); font-weight: 600; font-size: 12px; }
    .param-item-val .badge { font-size: 10.5px; padding: 1px 7px; }
    .param-card-footer { margin-top: auto; padding-top: 2px; font-size: 12.5px; }

    details.of-psnr-details {
      margin-top: 14px;
      border: 1px solid var(--line); border-radius: 8px;
      background: #ffffff; overflow: hidden;
    }
    details.of-psnr-details summary {
      list-style: none;
      padding: 10px 14px; cursor: pointer; background: #fafbfc;
      display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between;
      gap: 10px; font-size: 13px; color: var(--text);
    }
    details.of-psnr-details summary::-webkit-details-marker { display: none; }
    details.of-psnr-details summary:hover { background: var(--bg-subtle); }
    .of-caret {
      display: inline-block; font-size: 10px; color: var(--muted);
      transition: transform 0.15s ease; margin-right: 6px;
    }
    details.of-psnr-details[open] .of-caret { transform: rotate(90deg); }
    details.of-psnr-details[open] summary { border-bottom: 1px solid var(--line); }
    details.of-psnr-details .of-psnr-body { padding: 14px; background: #ffffff; }

    /* Validation Conclusion & Recommendation Box */
    .val-conclusion-box {
      margin-bottom: 16px; padding: 13px 16px; border-radius: 8px;
      border: 1px solid var(--line); background: #fafbfc;
      font-size: 13px; color: var(--text); display: flex; flex-direction: column; gap: 6px;
    }
    .val-conclusion-box.pass,
    .val-conclusion-box.fail,
    .val-conclusion-box.fatal,
    .val-conclusion-box.info { border: 1px solid var(--line); background: #fafbfc; }
    .val-conclusion-head { font-weight: 600; color: var(--text); display: flex; flex-wrap: wrap; align-items: center; gap: 8px; }
    .val-conclusion-list { margin: 2px 0 0 18px; padding: 0; display: flex; flex-direction: column; gap: 4px; color: var(--text-secondary); }
    .val-conclusion-list li { line-height: 1.5; }
    .blocking-panel {
      margin-top: 6px; padding: 10px 12px; border-radius: 6px;
      border: 1px solid var(--fail-border); background: #fffafa;
      display: flex; flex-direction: column; gap: 6px;
    }
    .blocking-panel-title {
      font-size: 12px; font-weight: 650; color: #991b1b;
      display: flex; flex-wrap: wrap; align-items: center; gap: 6px;
    }
    .blocking-remediation {
      margin-top: 2px; font-size: 12px; color: var(--text);
    }

    /* Findings */
    .finding-list { display: flex; flex-direction: column; gap: 10px; }
    .finding-item {
      border: 1px solid var(--line); border-left: 3px solid var(--line-strong);
      border-radius: 8px; padding: 14px 16px; background: #ffffff;
    }
    .finding-item.error { border-left-color: #dc2626; }
    .finding-item.warning { border-left-color: #d97706; }
    .finding-item.info { border-left-color: #9ca3af; }
    .finding-head {
      display: flex; flex-wrap: wrap; align-items: baseline; gap: 6px 8px;
      margin-bottom: 8px; font-size: 14px; line-height: 1.4;
    }
    .finding-head strong { color: var(--text); font-weight: 600; flex: 1 1 220px; min-width: 0; }
    .finding-details { font-size: 13px; color: var(--text-secondary); display: flex; flex-direction: column; gap: 4px; }
    details.raw-observed { margin-top: 6px; }
    details.raw-observed summary { cursor: pointer; color: var(--text-secondary); font-size: 12px; font-weight: 550; }
    details.raw-observed summary:hover { color: var(--accent); }
    details.raw-observed pre {
      margin: 6px 0 0; padding: 10px 12px; background: #fafbfc; border: 1px solid var(--line);
      border-radius: 6px; overflow-x: auto; max-height: 260px; color: var(--text);
    }
    .vqa-evidence-figure {
      display: block; max-width: 540px; border: 1px solid var(--line); border-radius: 7px;
      overflow: hidden; background: #ffffff; text-decoration: none;
    }
    .vqa-evidence-figure img { display: block; width: 100%; height: auto; }
    .vqa-evidence-caption {
      padding: 6px 10px; font-size: 11.5px; color: var(--muted);
      border-top: 1px solid var(--line); background: #fafbfc; font-family: ui-monospace, monospace;
    }

    /* Notice Banner for Shared Single-File Mode */
    .shared-notice {
      padding: 12px 16px; border-radius: 7px; border: 1px solid var(--line); border-left: 3px solid #18181b;
      background: #fafbfc; color: var(--text); display: flex; flex-wrap: wrap;
      align-items: center; justify-content: space-between; gap: 12px; font-size: 13px;
    }

    /* Modals */
    .modal-backdrop {
      position: fixed; inset: 0; background: rgba(17, 24, 39, 0.42);
      display: flex; align-items: center; justify-content: center; z-index: 100; padding: 24px;
    }
    .modal-box {
      width: min(920px, 94vw); max-height: 86vh; background: #ffffff;
      border: 1px solid var(--line); border-radius: 10px; display: flex; flex-direction: column;
      box-shadow: 0 20px 50px rgba(17, 24, 39, 0.16);
    }
    .modal-head {
      padding: 12px 18px; border-bottom: 1px solid var(--line);
      display: flex; align-items: center; justify-content: space-between; background: #fafbfc;
    }
    .modal-body { padding: 16px 18px; overflow: auto; flex: 1; }
    .modal-body pre {
      margin: 0; padding: 12px; background: #fafbfc; border-radius: 6px;
      border: 1px solid var(--line); overflow-x: auto; white-space: pre-wrap; word-break: break-word; color: var(--text);
    }
    .file-browser-list {
      border: 1px solid var(--line); border-radius: 7px; max-height: 280px; overflow-y: auto;
      background: #fafbfc;
    }
    .file-browser-item {
      padding: 7px 12px; border-bottom: 1px solid var(--line); display: flex; align-items: center;
      justify-content: space-between; cursor: pointer; font-family: ui-monospace, monospace; font-size: 12.5px;
    }
    .file-browser-item:hover { background: var(--bg-subtle); color: var(--text); }
    [hidden] { display: none !important; }
    @media (max-width: 1100px) {
      .pipeline-grid { grid-template-columns: repeat(2, 1fr); }
      .ic-panels, .sbs-grid { grid-template-columns: 1fr; }
      .ic-values { grid-template-columns: 1fr 1fr; }
    }
    @media (max-width: 960px) {
      header.top-bar { padding: 8px 14px; }
      .brand { flex: 1 1 220px; }
      main { padding: 14px 14px 40px; gap: 14px; }
      .card-header { padding: 12px 14px; }
      .card-body { padding: 14px; }
      .compare-selector-bar, .wipe-toolbar, .wipe-stage-wrap, .ic-toolbar, .ic-summary, .ic-panels {
        padding-left: 14px; padding-right: 14px;
      }
      .ab-selector-grid { grid-template-columns: 1fr; gap: 8px; }
      .ab-selector-grid > div[style*="align-items:center"] { justify-content: flex-start; }
      table.data-table.val-table td.val-col-item { min-width: 120px; }
      table.data-table.val-table td.val-col-conclusion { min-width: 220px; }
      table.data-table.val-table td.val-col-config { min-width: 150px; }
    }
    @media (max-width: 640px) {
      .pipeline-grid { grid-template-columns: 1fr; }
      .ic-values { grid-template-columns: 1fr; }
    }
  </style>
</head>
<body>
  <header class="top-bar">
    <div class="brand">
      <a id="btn-back-batch" class="btn-back-batch" href="../index.html" hidden title="Return to Batch Verification Overview">
        ← Batch Dashboard
      </a>
      <img class="brand-mark" src="__FAVICON_DATA_URI__" alt="Report icon">
      <h1 id="page-title">Dataset Validation &amp; Replay Report</h1>
    </div>
    <nav class="nav-tabs" id="top-nav">
      <button class="nav-tab active" data-jump="sec-overview">Overview</button>
      <button class="nav-tab" data-jump="sec-dataset">Dataset &amp; Spec</button>
      <button class="nav-tab" data-jump="sec-cascade" id="nav-cascade-btn">Integration Validation</button>
      <button class="nav-tab" data-jump="sec-variants">Variant Matrix</button>
      <button class="nav-tab" data-jump="sec-compare" id="nav-compare-btn">Variant Visual Compare</button>
      <button class="nav-tab" data-jump="sec-visual-qa" id="nav-visual-qa-btn" hidden>Visual QA</button>
      <button class="nav-tab" data-jump="sec-findings">Findings &amp; Diagnostics</button>
    </nav>
  </header>

  <main id="main-container">
    <!-- Batch Mode Section (ONLY section shown when mode === 'batch') -->
    <section class="card" id="sec-batch" hidden>
      <div class="card-header">
        <h2>Batch Dataset Verification Overview</h2>
        <code id="batch-workspace-path"></code>
      </div>
      <div class="card-body">
        <div class="table-wrap">
          <table class="data-table" id="batch-table">
            <thead>
              <tr>
                <th>Dataset</th>
                <th>Sample / Profile</th>
                <th>Seq / Scale</th>
                <th>Dataset Spec Check</th>
                <th class="batch-int-col">Integration Validation</th>
                <th class="batch-replay-col">Dataset Replay</th>
                <th class="batch-replay-col">Video Generation</th>
                <th>Dataset Report</th>
              </tr>
            </thead>
            <tbody id="batch-tbody"></tbody>
          </table>
        </div>
        <h3 style="margin: 22px 0 12px; font-size: 14.5px; color: var(--text);">Dataset Summaries</h3>
        <div id="batch-cards-container" class="cascade-grid"></div>
      </div>
    </section>

    <!-- 1. Pipeline Stage Overview -->
    <section class="card" id="sec-overview">
      <div class="card-header">
        <h2 id="sec-overview-title">Pipeline Overview</h2>
      </div>
      <div class="card-body">
        <div class="pipeline-grid" id="pipeline-stages"></div>
      </div>
    </section>

    <!-- 2. Dataset Information & Spec Check -->
    <section class="card" id="sec-dataset">
      <div class="card-header">
        <h2>Dataset Information &amp; Spec Check</h2>
        <div style="display:flex;align-items:center;gap:10px;flex-wrap:wrap;">
          <span class="brand-sub" id="dataset-info-sub"></span>
          <span class="badge" id="spec-status-badge" hidden>—</span>
        </div>
      </div>
      <div class="card-body" id="dataset-info-body"></div>
    </section>

    <!-- 3. Integration Validation -->
    <section class="card" id="sec-cascade">
      <div class="card-header">
        <h2 id="sec-cascade-title">Integration Validation</h2>
        <span class="badge" id="preval-status-badge">—</span>
      </div>
      <div class="card-body" id="cascade-body"></div>
    </section>

    <!-- 3. Replay Variant Matrix -->
    <section class="card" id="sec-variants">
      <div class="card-header">
        <h2>Replay Variant Matrix <span class="badge" id="variants-count-badge">0 variants</span></h2>
        <span class="brand-sub">Highlighted columns (★) indicate parameters that vary across variants</span>
      </div>
      <div class="card-body">
        <div class="table-wrap">
          <table class="data-table" id="variants-table">
            <thead id="variants-thead"></thead>
            <tbody id="variants-tbody"></tbody>
          </table>
        </div>
      </div>
    </section>

    <!-- 4. Interactive Variant Visual Compare (Wipe Slider + Frame Picker + Image Compare) -->
    <section class="card" id="sec-compare">
      <div class="card-header">
        <h2>
          Interactive Variant Visual Compare
          <span class="badge accent" id="compare-mode-badge">Wipe Slider &amp; EXR Pixel Diff</span>
        </h2>
        <div class="mode-switch" role="tablist" aria-label="Comparison Mode">
          <button class="mode-btn active" id="tab-btn-wipe" data-view="wipe">Split-Screen Wipe / Video (A ⟷ B)</button>
          <button class="mode-btn" id="tab-btn-pixel" data-view="pixel">Frame Image Compare (A | B | Δ Diff)</button>
          <button class="mode-btn" id="tab-btn-grid" data-view="grid" hidden>Comparison Grid MP4</button>
        </div>
      </div>

      <!-- Shared Single-File Notice (shown when neither local EXR/videos nor HTTP server are reachable) -->
      <div class="card-body" id="shared-single-file-banner" hidden>
        <div class="shared-notice">
          <div>
            <strong>Standalone Shared Report Mode</strong> — Local media files (<code>.exr</code> / <code>.mp4</code>) are not attached to this single-file HTML report.
            All dataset validation conclusions, replay variant matrix, configs, logs, and findings remain available in this report.
          </div>
          <button class="btn-sm" id="btn-force-open-ic">Open Manual Image Compare</button>
        </div>
      </div>

      <div id="compare-interactive-body">
        <!-- Variant A (Left) / Variant B (Right) Symmetric Selector & Per-Slot Diff Parameters + Frame Scrubber -->
        <div class="compare-selector-bar">
          <div class="ab-selector-grid">
            <div class="slot-card slot-card-a">
              <div class="slot-picker">
                <span class="slot-tag slot-a">A</span>
                <span class="slot-role-label">Left / Ref</span>
                <select id="select-variant-a" aria-label="Reference Variant A"></select>
              </div>
              <div class="slot-diff-params" id="slot-params-a"></div>
            </div>
            <div style="display:flex;align-items:center;">
              <button id="btn-swap-ab" title="Swap Variant A and Variant B" style="height:36px;font-weight:550;color:var(--text-secondary);">⇄ Swap A/B</button>
            </div>
            <div class="slot-card slot-card-b">
              <div class="slot-picker">
                <span class="slot-tag slot-b">B</span>
                <span class="slot-role-label">Right / Cand</span>
                <select id="select-variant-b" aria-label="Candidate Variant B"></select>
              </div>
              <div class="slot-diff-params" id="slot-params-b"></div>
            </div>
          </div>
          <div class="frame-picker-group">
            <label for="frame-number-input" style="font-size:12.5px;color:var(--text-secondary);font-weight:550;white-space:nowrap;">Frame</label>
            <button class="btn-sm" id="btn-frame-first" title="First Frame">⏮</button>
            <button class="btn-sm" id="btn-frame-prev" title="Previous Frame (Left Arrow)">◀</button>
            <input id="frame-number-input" type="number" min="0" value="0" title="Frame index (0-based)">
            <span id="frame-total-label" style="font-size:12px;color:var(--muted);white-space:nowrap;">/ 0</span>
            <input id="frame-slider" type="range" min="0" max="0" step="1" value="0" aria-label="Frame Scrubber">
            <button class="btn-sm" id="btn-frame-next" title="Next Frame (Right Arrow)">▶</button>
            <button class="btn-sm" id="btn-frame-last" title="Last Frame">⏭</button>
            <code id="frame-filename-badge" class="badge">—</code>
          </div>
        </div>

        <!-- Subview 1: Split-Screen Wipe & Synchronized Video View -->
        <div id="subview-wipe">
          <div class="wipe-toolbar">
            <button id="btn-video-play" class="btn-primary">▶ Play Sync</button>
            <label style="display:inline-flex;align-items:center;gap:6px;font-size:12.5px;color:var(--text-secondary);font-weight:550;">
              Speed
              <select id="select-video-speed" style="width:78px;">
                <option value="0.25">0.25×</option>
                <option value="0.5">0.5×</option>
                <option value="1" selected>1.0×</option>
              </select>
            </label>
            <label style="display:inline-flex;align-items:center;gap:6px;font-size:12.5px;color:var(--text-secondary);font-weight:550;">
              Layout
              <select id="select-wipe-layout" style="width:165px;">
                <option value="wipe" selected>Split-Screen Wipe (A ⟷ B)</option>
                <option value="sbs">Side-by-Side (A | B)</option>
              </select>
            </label>
            <div id="wipe-slider-ctl" style="display:inline-flex;align-items:center;gap:8px;">
              <span style="font-size:12px;color:var(--muted);font-weight:550;">Wipe Split</span>
              <button type="button" class="btn-sm" id="btn-wipe-split-50" title="Reset split to 50%">50%</button>
              <input id="wipe-split-range" type="range" min="0" max="100" step="0.5" value="50" style="width:130px;accent-color:var(--ink-btn);">
              <code id="wipe-split-label">50%</code>
            </div>
            <button id="btn-blink-ab" title="Click to toggle full-frame Variant A and Variant B">Blink A ↔ B</button>
            <div id="wipe-cs-wrap" style="display:inline-flex;align-items:center;gap:4px;" title="Toggle matched comparison color space between Tonemapped and Linear HDR">
              <span style="font-size:12px;color:var(--muted);font-weight:550;">Color Space</span>
              <button type="button" class="btn-sm btn-primary" id="btn-cs-tonemapped">Tonemapped</button>
              <button type="button" class="btn-sm" id="btn-cs-linear">Linear HDR</button>
              <span class="badge" id="badge-cs-ldr" hidden>LDR (Matched)</span>
            </div>
            <div style="display:inline-flex;align-items:center;gap:6px;margin-left:auto;">
              <span style="font-size:12px;color:var(--muted);font-weight:550;">Zoom</span>
              <button class="btn-sm" id="btn-wipe-reset-zoom">100%</button>
              <input id="wipe-zoom-range" type="range" min="50" max="800" step="10" value="100" style="width:110px;accent-color:var(--ink-btn);">
              <code id="wipe-zoom-label">100%</code>
              <button class="btn-sm" id="btn-inspect-frame-in-ic" title="Inspect this frame in 3-Panel EXR Pixel Compare">Inspect Frame in A|B|Δ →</button>
            </div>
          </div>

          <div class="wipe-stage-wrap">
            <video id="video-a" class="wipe-decoder-video" muted loop playsinline preload="auto"></video>
            <video id="video-b" class="wipe-decoder-video" muted loop playsinline preload="auto"></video>
            <!-- Single-Canvas Wipe Viewport: identical GPU sampling pipeline for A and B across all browsers -->
            <div class="wipe-viewport" id="wipe-viewport">
              <div class="wipe-corner-label left" id="wipe-label-a">A</div>
              <div class="wipe-corner-label right" id="wipe-label-b">B</div>
              <canvas id="wipe-canvas" class="wipe-canvas"></canvas>
              <div class="wipe-divider" id="wipe-divider" style="left: 50%;">
                <div class="wipe-handle">⟷</div>
              </div>
            </div>

            <!-- Side-by-Side Canvas Viewport -->
            <div class="sbs-grid" id="sbs-viewport" hidden>
              <div class="sbs-box">
                <div class="sbs-box-head"><strong id="sbs-label-a">A</strong><span class="badge">Reference</span></div>
                <canvas id="sbs-canvas-a" class="sbs-canvas"></canvas>
              </div>
              <div class="sbs-box">
                <div class="sbs-box-head"><strong id="sbs-label-b">B</strong><span class="badge">Candidate</span></div>
                <canvas id="sbs-canvas-b" class="sbs-canvas"></canvas>
              </div>
            </div>
          </div>
        </div>

        <!-- Subview 2: 3-Panel Pixel Image Compare (ngtools/image_compare architecture + browser EXR decoder) -->
        <div id="subview-pixel" hidden>
          <div class="ic-toolbar" aria-label="Image Compare Settings">
            <div class="ic-control ic-threshold">
              <label for="ic-threshold">Diff Threshold <span style="color:var(--muted);font-weight:400;font-size:11.5px;">Raw RGB max(|ΔR|,|ΔG|,|ΔB|)</span></label>
              <div class="ic-threshold-inputs">
                <input id="ic-threshold" type="number" value="0.01" min="0" step="0.01">
                <input id="ic-threshold-slider" type="range" min="0" max="1" step="0.001" value="0.01">
              </div>
            </div>
            <label class="ic-control">
              Diff View
              <select id="ic-diff-mode">
                <option value="overlay">Red Overlay</option>
                <option value="mask">Black Mask</option>
              </select>
            </label>
            <label class="ic-control">
              Compare Space
              <select id="ic-color-space">
                <option value="tonemapped" selected>Tonemapped (Matched)</option>
                <option value="linear">Linear (Inv-Tonemap / Bright)</option>
              </select>
            </label>
            <label class="ic-control">
              Display Transfer
              <select id="ic-transfer">
                <option value="auto" selected>Auto (Scene Exposure + sRGB)</option>
                <option value="linear">Linear → sRGB (1.0× Raw)</option>
                <option value="srgb">Raw / sRGB</option>
              </select>
            </label>
            <label class="ic-control">
              Exposure (EV)
              <input id="ic-exposure" type="number" min="-20" max="20" step="0.5" value="0" style="width:78px;">
            </label>
            <label class="ic-check">
              <input id="ic-vflip" type="checkbox"> Vertical Flip
            </label>
            <div class="ic-control">
              <label for="ic-zoom-slider">Zoom (Sync 3 Panels)</label>
              <div class="ic-zoom-group">
                <button id="ic-fit">Fit</button>
                <select id="ic-zoom" style="width:86px;">
                  <option value="fit">Fit</option>
                  <option value="0.25">25%</option>
                  <option value="0.5">50%</option>
                  <option value="1">100%</option>
                  <option value="2">200%</option>
                  <option value="4">400%</option>
                  <option value="8">800%</option>
                  <option value="16">1600%</option>
                  <option id="ic-zoom-custom" value="custom" disabled hidden>Custom</option>
                </select>
                <input id="ic-zoom-slider" class="ic-zoom-slider" type="range" min="0" max="1000" step="1" value="624">
                <output id="ic-zoom-value" class="ic-zoom-readout">100%</output>
              </div>
            </div>
            <button id="ic-export" disabled>Export Diff PNG</button>
          </div>

          <div class="ic-summary">
            <div><span>Pixels &gt; Threshold</span><strong id="ic-changed">—</strong></div>
            <div><span>Changed Ratio</span><strong id="ic-percent">—</strong></div>
            <div><span>Max Diff</span><strong id="ic-maximum">—</strong></div>
            <div><span>Mean Diff</span><strong id="ic-mean">—</strong></div>
            <p id="ic-status" role="status">Loading selected variant EXR frames…</p>
          </div>

          <div class="ic-message" id="ic-message" role="alert" hidden></div>

          <div class="ic-panels">
            <article class="ic-panel" data-slot="a">
              <div class="ic-panel-header">
                <span class="slot-tag slot-a">A</span>
                <div class="ic-file-info">
                  <strong id="ic-name-a">Reference Image (A)</strong>
                  <span id="ic-meta-a">EXR / PNG / JPEG / BMP / WebP</span>
                </div>
                <button class="btn-sm" id="btn-open-img-a">Open Image…</button>
                <input id="ic-file-a" type="file" accept=".exr,.png,.jpg,.jpeg,.bmp,.webp" hidden>
              </div>
              <div class="ic-viewport" id="ic-view-a">
                <canvas id="ic-canvas-a" hidden></canvas>
                <div class="ic-empty" id="ic-empty-a">
                  <p>Loading Reference Image (A)…</p>
                  <small>Click "Open Image…" to pick from workspace server or local disk</small>
                </div>
                <div class="ic-crosshair" hidden></div>
              </div>
            </article>

            <article class="ic-panel" data-slot="b">
              <div class="ic-panel-header">
                <span class="slot-tag slot-b">B</span>
                <div class="ic-file-info">
                  <strong id="ic-name-b">Candidate Image (B)</strong>
                  <span id="ic-meta-b">EXR / PNG / JPEG / BMP / WebP</span>
                </div>
                <button class="btn-sm" id="btn-open-img-b">Open Image…</button>
                <input id="ic-file-b" type="file" accept=".exr,.png,.jpg,.jpeg,.bmp,.webp" hidden>
              </div>
              <div class="ic-viewport" id="ic-view-b">
                <canvas id="ic-canvas-b" hidden></canvas>
                <div class="ic-empty" id="ic-empty-b">
                  <p>Loading Candidate Image (B)…</p>
                  <small>Click "Open Image…" to pick from workspace server or local disk</small>
                </div>
                <div class="ic-crosshair" hidden></div>
              </div>
            </article>

            <article class="ic-panel">
              <div class="ic-panel-header">
                <span class="slot-tag slot-diff">Δ</span>
                <div class="ic-file-info">
                  <strong>Pixel Difference</strong>
                  <span>max(|ΔR|, |ΔG|, |ΔB|) &gt; threshold</span>
                </div>
              </div>
              <div class="ic-viewport" id="ic-view-diff">
                <canvas id="ic-canvas-diff" hidden></canvas>
                <div class="ic-empty" id="ic-empty-diff">
                  <p>Pixel diff mask &amp; overlay</p>
                  <small>Exposure &amp; transfer affect preview only, not raw RGB diff</small>
                </div>
                <div class="ic-crosshair" hidden></div>
              </div>
            </article>
          </div>

          <div class="ic-inspector">
            <div class="ic-probe-title">
              Pixel Probe <span id="ic-coordinate">Move mouse over image · Click to lock coordinate</span>
              <button class="btn-sm" id="ic-unlock" hidden>Unlock</button>
            </div>
            <div class="ic-values">
              <div><span>A · RGB</span><code id="ic-pixel-a">—</code></div>
              <div><span>B · RGB</span><code id="ic-pixel-b">—</code></div>
              <div><span>|Δ| · RGB</span><code id="ic-pixel-delta">—</code></div>
              <div><span>Max Channel Diff</span><code id="ic-pixel-max">—</code></div>
            </div>
          </div>
        </div>

        <!-- Subview 3: Comparison Grid MP4 -->
        <div id="subview-grid" class="wipe-stage-wrap" hidden>
          <div class="sbs-box">
            <div class="sbs-box-head"><strong>Multi-Variant Comparison Grid (comparison.mp4)</strong></div>
            <video id="video-grid" controls loop playsinline style="width:100%;max-height:68vh;background:#0f172a;"></video>
          </div>
        </div>
      </div>
    </section>

    <!-- 4.5 Visual QA & Recommendations (optional; shown when reports/visual-qa.json exists) -->
    <section class="card" id="sec-visual-qa" hidden>
      <div class="card-header">
        <h2>Visual QA &amp; Recommendations</h2>
        <span class="brand-sub" id="visual-qa-meta"></span>
      </div>
      <div class="card-body" id="visual-qa-body"></div>
    </section>

    <!-- 5. Findings & Diagnostics (collapsed by default when Visual QA is present) -->
    <section class="card" id="sec-findings">
      <div class="card-header">
        <h2>Validation Findings &amp; Diagnostics <span class="badge" id="findings-count-badge">0</span></h2>
        <div style="display:flex;align-items:center;gap:10px;flex-wrap:wrap;">
          <div class="mode-switch" id="finding-filters">
            <button class="mode-btn active" data-sev="all">All</button>
            <button class="mode-btn" data-sev="error">Errors</button>
            <button class="mode-btn" data-sev="warning">Warnings</button>
            <button class="mode-btn" data-sev="info">Info</button>
          </div>
          <button type="button" class="btn-sm" id="btn-toggle-findings" aria-expanded="true">Collapse</button>
        </div>
      </div>
      <div class="card-body" id="findings-card-body">
        <div class="finding-list" id="findings-list"></div>
      </div>
    </section>
  </main>

  <!-- Modal for viewing Config JSON / Replay Log -->
  <div class="modal-backdrop" id="modal-backdrop" hidden>
    <div class="modal-box" role="dialog" aria-modal="true">
      <div class="modal-head">
        <strong id="modal-title">Details</strong>
        <button class="btn-sm" id="modal-close">✕ Close</button>
      </div>
      <div class="modal-body">
        <pre id="modal-pre"></pre>
      </div>
    </div>
  </div>

  <!-- Modal for selecting Host / Workspace Images or Local Client File -->
  <div class="modal-backdrop" id="img-picker-modal" hidden>
    <div class="modal-box" role="dialog" aria-modal="true" style="width:min(760px, 94vw);">
      <div class="modal-head">
        <strong id="img-picker-title">Select Image for Slot A</strong>
        <button class="btn-sm" id="img-picker-close">✕ Close</button>
      </div>
      <div class="modal-body" style="display:flex;flex-direction:column;gap:16px;">
        <!-- Option 1: Workspace Variant EXR Picker -->
        <div style="padding:12px 14px;border:1px solid var(--line);border-radius:8px;background:#f8fafc;">
          <div style="font-weight:600;margin-bottom:8px;">1. Select Workspace Variant EXR Frame</div>
          <div style="display:flex;flex-wrap:wrap;gap:8px;align-items:center;">
            <select id="picker-variant-select" style="flex:1;min-width:220px;"></select>
            <select id="picker-frame-select" style="width:140px;"></select>
            <button class="btn-primary" id="btn-picker-load-variant">Load Variant EXR</button>
          </div>
        </div>

        <!-- Option 2: Host HTTP Server Directory Browser -->
        <div style="padding:12px 14px;border:1px solid var(--line);border-radius:8px;background:#ffffff;">
          <div style="display:flex;align-items:center;justify-content:space-between;margin-bottom:8px;">
            <strong>2. Browse Host / Workspace Directory (<code>http.server</code>)</strong>
            <code id="picker-cwd-label" style="color:var(--muted);">./</code>
          </div>
          <div style="display:flex;gap:8px;margin-bottom:10px;">
            <input type="text" id="picker-custom-url" placeholder="Relative path on host server, e.g. results/v00.../output/.../0000.exr" style="flex:1;">
            <button id="btn-picker-load-url">Load Path</button>
          </div>
          <div class="file-browser-list" id="picker-dir-list"></div>
        </div>

        <!-- Option 3: Client browser file upload -->
        <div style="display:flex;align-items:center;justify-content:space-between;padding-top:4px;border-top:1px solid var(--line);">
          <span style="font-size:12.5px;color:var(--muted);">Or open an image file from your current browser machine:</span>
          <button id="btn-picker-local-file">Choose Local File…</button>
        </div>
      </div>
    </div>
  </div>

  <script id="workspace-report-data" type="application/json">__EMBEDDED_REPORT_JSON__</script>
  <script>
  (() => {
    const $ = id => document.getElementById(id);
    const esc = value => {
      if (value === null || value === undefined) return '—';
      const str = typeof value === 'string' ? value : JSON.stringify(value);
      return str
        .replace(/&/g, '&amp;')
        .replace(/</g, '&lt;')
        .replace(/>/g, '&gt;')
        .replace(/"/g, '&quot;')
        .replace(/'/g, '&#39;');
    };
    const safeRelReportHref = value => {
      if (typeof value !== 'string') return null;
      const trimmed = value.trim();
      if (!trimmed || trimmed.startsWith('/') || trimmed.startsWith('\\') || trimmed.includes(':') || /[\x00-\x20"<>\\]/.test(trimmed)) {
        return null;
      }
      if (!trimmed.toLowerCase().endsWith('.html')) {
        return null;
      }
      return trimmed;
    };
    const safeRelPngSrc = value => {
      if (typeof value !== 'string') return null;
      const trimmed = value.trim();
      if (!trimmed || trimmed.startsWith('/') || trimmed.startsWith('\\') || trimmed.includes(':') || /[\x00-\x20"<>\\]/.test(trimmed)) {
        return null;
      }
      if (!trimmed.toLowerCase().endsWith('.png')) {
        return null;
      }
      return trimmed;
    };
    const safeRelMp4Src = value => {
      if (typeof value !== 'string') return null;
      const trimmed = value.trim();
      if (!trimmed || trimmed.startsWith('/') || trimmed.startsWith('\\') || trimmed.includes(':') || /[\x00-\x20"<>\\]/.test(trimmed)) {
        return null;
      }
      if (!trimmed.toLowerCase().endsWith('.mp4')) {
        return null;
      }
      return trimmed;
    };
    const statusClass = status => {
      const s = String(status || '').toUpperCase();
      if (s === 'PASS' || s === 'CONFIRMED' || s === 'DRY_RUN' || s === 'NORMAL' || s === 'NO_WARNING' || s === 'MATCH') return 'pass';
      if (s === 'FAIL' || s === 'FATAL' || s === 'ERROR' || s === 'DECLARATION_MISMATCH' || s === 'VIEWPROJ_MISMATCH_FLIP_RESOLVABLE') return 'fail';
      if (s.includes('WARN') || s.includes('PARTIAL') || s.includes('MISMATCH') || s === 'ABNORMAL') return 'warn';
      return '';
    };
    const isSpecCheckFindingId = checkId => {
      const cid = String(checkId || '');
      if (cid === 'metadata.viewproj.jittered') return false;
      if (cid.startsWith('metadata.') || cid.startsWith('lane.') || cid.startsWith('exr.') || cid.startsWith('dimensions.') || cid.startsWith('file.') || cid.startsWith('dataset.')) return true;
      return ['exposure.missing', 'exposure.invalid', 'exposure.non_finite', 'exposure.non_positive', 'exposure.out_of_range'].includes(cid);
    };
    const formatIntegrationStageLabel = sample => {
      const s = String(sample || '').toUpperCase();
      return s ? `${s} Integration Validation` : 'Integration Validation';
    };

    function resolveSequenceParameters(preValidation, sequence) {
      const seqs = (preValidation && preValidation.sequences) || [];
      const seqObj = seqs.find(s => s.sequence === sequence) || seqs[0] || null;
      const seqId = (seqObj && seqObj.sequence) || sequence;
      const recSeq = (((preValidation || {}).replay_recommendation || {}).sequences || {})[seqId] || {};
      const parameters = (seqObj && seqObj.parameter_resolution) || recSeq.parameters || {};
      return { seqObj, parameters };
    }

    function summarizeFrameArray(arr) {
      if (!Array.isArray(arr) || !arr.length) return '0 frames []';
      if (arr.length === 1) return `1 frame (${arr[0]})`;
      const steps = new Set();
      for (let i = 0; i < arr.length - 1; i++) {
        steps.add(Number(arr[i + 1]) - Number(arr[i]));
      }
      if (steps.size === 1) {
        const step = Array.from(steps)[0];
        return `${arr.length} frames (${arr[0]}..${arr[arr.length - 1]}, step ${step})`;
      }
      const head = arr.slice(0, 8).join(', ');
      return `${arr.length} frames [${head}${arr.length > 8 ? `, ... ${arr[arr.length - 1]}` : ''}]`;
    }

    function computeAlignmentMismatch(observed, expected) {
      if (!Array.isArray(observed)) return null;
      const candidates = [];
      if (Array.isArray(expected)) {
        candidates.push(['expected', expected]);
      } else if (expected && typeof expected === 'object') {
        Object.entries(expected).forEach(([k, v]) => {
          if (Array.isArray(v)) candidates.push([k, v]);
        });
      }
      if (!candidates.length) return null;
      const obsSet = new Set(observed);
      let best = null;
      candidates.forEach(([name, cand]) => {
        const candSet = new Set(cand);
        const missing = cand.filter(x => !obsSet.has(x));
        const extra = observed.filter(x => !candSet.has(x));
        const diffCount = missing.length + extra.length;
        if (!best || diffCount < best.diffCount) {
          best = { name, cand, missing, extra, diffCount };
        }
      });
      return { candidates, best };
    }

    function normalizeFindingLocation(f) {
      let loc = (f && f.path) || '';
      if (f && f.frame != null && loc.toLowerCase().endsWith('.exr')) {
        const slash = loc.lastIndexOf('/');
        if (slash > 0) loc = loc.slice(0, slash);
      }
      if (f && f.check_id === 'optical_flow.not_compared' && f.observed && typeof f.observed === 'object' && f.observed.lane) {
        loc = String(f.observed.lane);
      }
      return loc;
    }

    function groupStageFindings(findingsList) {
      const map = new Map();
      (findingsList || []).forEach(f => {
        if (!f || typeof f !== 'object') return;
        const sev = String(f.severity || 'info').toLowerCase();
        const loc = normalizeFindingLocation(f);
        const msg = String(f.message || '');
        const key = JSON.stringify([sev, f.check_id || '', f.sequence || '', loc, msg]);
        let g = map.get(key);
        if (!g) {
          g = {
            severity: sev,
            check_id: f.check_id || '',
            sequence: f.sequence || '',
            path: loc,
            message: msg,
            observed: f.observed,
            expected: f.expected,
            occurrences: 0,
            frames: [],
          };
          map.set(key, g);
        }
        g.occurrences += 1;
        if (f.frame !== null && f.frame !== undefined && !g.frames.includes(f.frame)) {
          g.frames.push(f.frame);
        }
      });
      const sevRank = { fatal: 0, error: 1, warning: 2, info: 3 };
      const grouped = Array.from(map.values()).sort(
        (a, b) => (sevRank[a.severity] ?? 9) - (sevRank[b.severity] ?? 9)
      );
      grouped.forEach(g => {
        g.frames.sort((a, b) => (Number(a) - Number(b)) || String(a).localeCompare(String(b)));
      });
      return grouped;
    }

    function formatStageFindingLine(g) {
      const cid = String(g.check_id || '');
      const sevLabel = g.severity ? `${g.severity.charAt(0).toUpperCase()}${g.severity.slice(1)}` : 'Info';
      const pathPart = g.path ? ` <span style="color:var(--muted);">(${esc(g.path)})</span>` : '';
      let detail = esc(g.message);
      if (cid.endsWith('.frame_alignment') && Array.isArray(g.observed) && g.observed.length > 0) {
        const info = computeAlignmentMismatch(g.observed, g.expected);
        if (info && info.best) {
          const obsSummary = summarizeFrameArray(g.observed);
          const expSummary = summarizeFrameArray(info.best.cand);
          const missPart = info.best.missing.length ? `missing ${summarizeFrameArray(info.best.missing)}` : '';
          const extraPart = info.best.extra.length ? `unexpected ${summarizeFrameArray(info.best.extra)}` : '';
          const diffPart = [missPart, extraPart].filter(Boolean).join(', ');
          detail = `observed ${esc(obsSummary)} vs. expected ${esc(expSummary)}${diffPart ? ` — ${esc(diffPart)}` : ''}`;
        }
      } else if (cid === 'dimensions.scale_mismatch' && g.observed && g.expected) {
        const obsW = g.observed.width, obsH = g.observed.height;
        const expW = g.expected.width, expH = g.expected.height;
        const sc = g.expected.scale || '';
        detail = `observed <code>${esc(obsW)}×${esc(obsH)}</code> vs. expected <code>${esc(expW)}×${esc(expH)}</code>${sc ? ` for <code>${esc(sc)}</code>` : ''}; replay uses actual render dimensions`;
      } else if (g.occurrences > 1) {
        const countNote = g.frames.length > 1
          ? `${g.frames.length} frames: ${g.frames.slice(0, 8).join(', ')}${g.frames.length > 8 ? ', …' : ''}`
          : `${g.occurrences} occurrences`;
        detail = `${detail} <span style="color:var(--muted);">(${esc(countNote)})</span>`;
      }
      return `<li style="line-height:1.55;color:var(--text-secondary);"><strong style="color:var(--text);">${esc(sevLabel)}:</strong> <code>${esc(cid)}</code>${pathPart} — ${detail}</li>`;
    }

    function renderGroupedFindingsBlock(groups, maxVisible = 6) {
      if (!groups.length) return '';
      const headItems = groups.slice(0, maxVisible).map(formatStageFindingLine).join('');
      const rest = groups.slice(maxVisible);
      const restHtml = rest.length
        ? `<details style="margin-top:6px;"><summary style="cursor:pointer;font-size:12px;color:var(--muted);font-weight:550;">Show ${rest.length} more finding(s)</summary><ul class="val-conclusion-list">${rest.map(formatStageFindingLine).join('')}</ul></details>`
        : '';
      return `<ul class="val-conclusion-list">${headItems}</ul>${restHtml}`;
    }

    function buildSpecCheckSummaryHtml(preObj, seq, specStatus) {
      if (!preObj || specStatus === 'NOT_RUN') return '';
      const status = String(specStatus || preObj.status || 'PASS').toUpperCase();
      const seqId = (seq && seq.sequence) || null;
      const rr = (seq && seq.replayable_range) || null;
      const replayable = preObj.replayable !== false && status !== 'FATAL' && (!rr || rr.replayable !== false);
      const specFindings = (preObj.findings || []).filter(
        f => (!seqId || !f.sequence || f.sequence === seqId)
          && isSpecCheckFindingId(f.check_id)
          && ['fatal', 'error', 'warning'].includes(String(f.severity || '').toLowerCase())
          && !f.resolved_by_visual_qa
      );
      const groups = groupStageFindings(specFindings);
      const hasError = groups.some(g => g.severity === 'fatal' || g.severity === 'error');
      const hasWarn = groups.some(g => g.severity === 'warning');
      const boxCls = (!replayable || hasError || status === 'FAIL') ? 'fail' : (hasWarn ? 'warn' : 'pass');

      const lanes = (seq && Array.isArray(seq.lanes)) ? seq.lanes : [];
      const colorLane = lanes.find(l => l && l.name === 'color') || lanes[0] || null;
      const totalFrames = (colorLane && colorLane.frame_count) || (seq && seq.frame_count) || 0;

      let blockingItems = [];
      if (!replayable) {
        const rawBlocking = Array.isArray(preObj.blocking_findings) ? preObj.blocking_findings : [];
        blockingItems = rawBlocking.filter(b => b && b.check_id && (!seqId || !b.sequence || b.sequence === seqId));
      }

      let replayText = '';
      if (!replayable) {
        const badges = blockingItems.map(b => `<span class="badge fail"><code>${esc(b.check_id)}</code></span>`).join(' ');
        replayText = blockingItems.length
          ? `Not replayable — blocked by ${badges}. Resolve capture issues below before running Dataset Replay.`
          : 'Not replayable — resolve Dataset Spec Check errors before running Dataset Replay.';
      } else if (rr && rr.replayable && rr.truncated) {
        replayText = `Replayable on contiguous aligned prefix <code>${esc(rr.contiguous_prefix_steps)}/${esc(rr.declared_steps)}</code> steps (frames <code>${esc(rr.first_frame)}..${esc(rr.last_frame)}</code>).`;
      } else {
        replayText = totalFrames > 0
          ? `Replayable — all <code>${esc(totalFrames)}</code> aligned frames are ready for replay.`
          : 'Replayable — dataset structure and timeline are ready for replay.';
      }

      const blockingHtml = (!replayable && blockingItems.length)
        ? `
          <div class="blocking-panel">
            <div class="blocking-panel-title">Blocking Spec Check Errors &amp; Capture Remediation (${blockingItems.length})</div>
            <ul class="val-conclusion-list">
              ${blockingItems.map(b => {
                const cntText = b.count > 1 ? ` (${esc(b.count)} occurrences)` : '';
                const remText = b.remediation
                  ? `<div class="blocking-remediation"><strong>Remediation:</strong> ${esc(b.remediation)}</div>`
                  : '';
                return `<li><strong style="color:#991b1b;">${esc(String(b.severity || 'error').toUpperCase())}:</strong> <code>${esc(b.check_id)}</code>${cntText} — ${esc(b.message)}${remText}</li>`;
              }).join('')}
            </ul>
          </div>
        `
        : '';

      const emptyNote = (replayable && groups.length === 0 && status !== 'FAIL')
        ? '<div style="font-size:12.5px;color:var(--muted);">Dataset Spec Check passed with 0 errors and 0 warnings.</div>'
        : '';

      return `
        <div class="val-conclusion-box ${boxCls}" id="spec-check-summary" style="margin-top:14px;margin-bottom:0;">
          <div class="val-conclusion-head">
            <span>Replayability:</span>
            <span style="font-weight:450;color:var(--text-secondary);">${replayText}</span>
          </div>
          ${blockingHtml}
          ${emptyNote}
          ${renderGroupedFindingsBlock(groups, 6)}
        </div>
      `;
    }

    function buildIntegrationSummaryHtml(preObj, seq, params, stageTitle, intStatus) {
      if (!preObj || !seq || intStatus === 'NOT_RUN') return '';
      const info = analyzeValidationConclusion(preObj, seq, params);
      const seqId = seq.sequence || '0000';
      const intFindings = (preObj.findings || []).filter(
        f => (!f.sequence || f.sequence === seqId)
          && !isSpecCheckFindingId(f.check_id)
          && ['fatal', 'error', 'warning'].includes(String(f.severity || '').toLowerCase())
          && !f.resolved_by_visual_qa
      );
      const groups = groupStageFindings(intFindings);
      const errCount = groups.filter(g => g.severity === 'fatal' || g.severity === 'error').length;
      const warnCount = groups.filter(g => g.severity === 'warning').length;
      const boxCls = errCount > 0 ? 'fail' : (warnCount > 0 ? 'warn' : 'pass');

      const variantCount = info ? info.variantCount : 0;
      const sweepAxes = info ? info.sweepAxes : [];
      let sweepNote = '';
      if (variantCount > 0) {
        const axisPart = sweepAxes.length > 0 ? ` sweeping <code>${esc(sweepAxes.join(', '))}</code>` : ' (all parameters confirmed)';
        sweepNote = `Planned <code>${esc(variantCount)}</code> candidate variant${variantCount === 1 ? '' : 's'}${axisPart}.`;
      }

      const countsParts = [];
      if (errCount > 0) countsParts.push(`<strong>${errCount} error${errCount === 1 ? '' : 's'}</strong>`);
      if (warnCount > 0) countsParts.push(`<strong>${warnCount} warning${warnCount === 1 ? '' : 's'}</strong>`);
      const label = stageTitle || 'Integration Validation';
      const headText = countsParts.length > 0
        ? `<span><strong>${esc(label)}:</strong> detected ${countsParts.join(' and ')}${sweepNote ? ` · ${sweepNote}` : ''}</span>`
        : `<span><strong>${esc(label)}:</strong> No semantic convention errors or warnings.${sweepNote ? ` ${sweepNote}` : ''}</span>`;

      return `
        <div class="val-conclusion-box ${boxCls}" id="val-conclusion-summary">
          <div class="val-conclusion-head">${headText}</div>
          ${renderGroupedFindingsBlock(groups, 6)}
        </div>
      `;
    }

    function analyzeValidationConclusion(preObj, seq, params) {
      if (!preObj || !seq) return null;
      const status = String(preObj.status || 'PASS').toUpperCase();
      const replayable = preObj.replayable !== false && status !== 'FATAL';
      const seqId = seq.sequence || '0000';
      const findings = (preObj.findings || []).filter(f => !f.sequence || f.sequence === seqId);
      const recSeq = (((preObj.replay_recommendation || {}).sequences || {})[seqId]) || {};
      const variantCount = Array.isArray(recSeq.recommended_variants) ? recSeq.recommended_variants.length : 0;

      const pr = params || {};
      const sweepLabels = [
        ['motion_vector_scale', 'MVScale'],
        ['jitter_scale', 'JitterScale'],
        ['reverse_z', 'ReverseZ'],
        ['flip_depth', 'FlipDepth'],
        ['motion_vectors_jitter_cancellation', 'MVJitterCancel'],
        ['transpose_view_projection', 'TransposeVP'],
      ];
      const sweepAxes = [];
      sweepLabels.forEach(([k, label]) => {
        const cands = Array.isArray((pr[k] || {}).candidates) ? pr[k].candidates.filter(v => v !== null) : [];
        if (cands.length > 1) {
          sweepAxes.push(`${label} ×${cands.length}`);
        }
      });

      const colorLane = (seq.lanes || []).find(l => l && l.name === 'color') || (seq.lanes || [])[0] || null;
      const alignedFramesCount = (colorLane && colorLane.frame_count) || seq.frame_count || 0;
      let framesLabel = alignedFramesCount > 0 ? `All ${alignedFramesCount} frames` : 'All frames';

      const specItems = [];
      const specShort = [];
      let specHasError = false;
      const integrationItems = [];
      const integrationShort = [];
      let integrationHasError = false;

      // 1. Check frame alignment / missing frames
      const alignFindings = findings.filter(f => String(f.check_id || '').endsWith('.frame_alignment'));
      const rr = seq.replayable_range || null;
      let prefixDesc = '';
      let prefixShort = '';
      if (replayable && rr && rr.replayable && rr.truncated) {
        prefixDesc = `the contiguous aligned prefix of <code>${esc(rr.contiguous_prefix_steps)}/${esc(rr.declared_steps)}</code> steps (frames <code>${esc(rr.first_frame)}..${esc(rr.last_frame)}</code>)`;
        prefixShort = `${rr.contiguous_prefix_steps}/${rr.declared_steps} steps (${rr.first_frame}..${rr.last_frame})`;
      }
      if (alignFindings.length > 0) {
        if (alignFindings.some(f => f.severity === 'error')) specHasError = true;
        const laneNames = alignFindings.map(f => String(f.check_id).replace(/^lane\.|\.frame_alignment$/g, ''));
        const firstF = alignFindings[0];
        const info = computeAlignmentMismatch(firstF.observed, firstF.expected);
        if (info && info.best && Array.isArray(firstF.observed) && firstF.observed.length > 0) {
          const obsSummary = summarizeFrameArray(firstF.observed);
          const expSummary = summarizeFrameArray(info.best.cand);
          const missSummary = info.best.missing.length ? `missing ${summarizeFrameArray(info.best.missing)}` : '';
          const extraSummary = info.best.extra.length ? `unexpected ${summarizeFrameArray(info.best.extra)}` : '';
          const detail = [missSummary, extraSummary].filter(Boolean).join(', ');
          if (replayable && !prefixDesc) {
            prefixDesc = `the contiguous aligned prefix of <code>${esc(firstF.observed.length)}</code> frames (<code>${esc(firstF.observed[0])}..${esc(firstF.observed[firstF.observed.length - 1])}</code>)`;
            prefixShort = `${firstF.observed.length} prefix frames (${firstF.observed[0]}..${firstF.observed[firstF.observed.length - 1]})`;
          }
          specItems.push(
            `<strong>Missing / misaligned frames</strong> (<code>lane.${esc(laneNames.join('/'))}.frame_alignment</code>): observed ${esc(obsSummary)} vs. expected ${esc(expSummary)}${detail ? ` — ${esc(detail)}` : ''}.`
          );
          specShort.push(
            info.best.missing.length
              ? `Missing ${info.best.missing.length} frames (${firstF.observed.length}/${info.best.cand.length})`
              : 'Frame alignment mismatch'
          );
        } else {
          specItems.push(
            `<strong>Frame timeline misalignment</strong> (<code>${esc(alignFindings.map(f => f.check_id).join(', '))}</code>): lane EXRs do not match the metadata timeline.`
          );
          specShort.push('Frame timeline misalignment');
        }
      }

      // 2. Check dimension / scale mismatches
      const dimFindings = findings.filter(f => String(f.check_id || '').startsWith('dimensions.'));
      dimFindings.forEach(f => {
        if (f.severity === 'error') specHasError = true;
        if (f.check_id === 'dimensions.scale_mismatch' && f.observed && f.expected) {
          const obsW = f.observed.width, obsH = f.observed.height;
          const expW = f.expected.width, expH = f.expected.height;
          const scaleName = f.expected.scale || preObj.scale || 'x2';
          specItems.push(
            `<strong>Scale dimension mismatch</strong> (<code>dimensions.scale_mismatch</code>): render lanes are <code>${esc(obsW)}×${esc(obsH)}</code> instead of expected <code>${esc(expW)}×${esc(expH)}</code> for scale <code>${esc(scaleName)}</code>.`
          );
          specShort.push(`Scale mismatch (${obsW}×${obsH} vs ${expW}×${expH})`);
        } else {
          specItems.push(`<strong>Dimension mismatch</strong> (<code>${esc(f.check_id)}</code>): ${esc(f.message)}`);
          specShort.push('Dimension mismatch');
        }
      });

      // 3. Check exposure findings
      const expFindings = findings.filter(f => String(f.check_id || '').startsWith('exposure.'));
      if (expFindings.length > 0) {
        if (expFindings.some(f => f.severity === 'error')) specHasError = true;
        const checkIds = Array.from(new Set(expFindings.map(f => f.check_id)));
        specItems.push(
          `<strong>Frame exposure metadata</strong> (<code>${esc(checkIds.join(', '))}</code>, ${expFindings.length} frame(s)): ${esc(expFindings[0].message)}`
        );
        specShort.push(`Exposure metadata (${expFindings.length}f)`);
      }

      // 4. Other dataset spec findings (exr.*, lane.*, metadata.* except metadata.viewproj.jittered)
      const otherSpecFindings = findings.filter(f => {
        const cid = String(f.check_id || '');
        if (cid === 'lane.directory.excluded' || cid.endsWith('.frame_alignment')) return false;
        if (cid.startsWith('dimensions.') || cid.startsWith('exposure.')) return false;
        return cid.startsWith('exr.') || cid.startsWith('lane.') || (cid.startsWith('metadata.') && cid !== 'metadata.viewproj.jittered');
      });
      if (otherSpecFindings.length > 0) {
        if (otherSpecFindings.some(f => f.severity === 'error')) specHasError = true;
        const checkIds = Array.from(new Set(otherSpecFindings.map(f => f.check_id)));
        specItems.push(
          `<strong>Metadata / EXR structure</strong> (<code>${esc(checkIds.join(', '))}</code>): ${esc(otherSpecFindings[0].message)}`
        );
        specShort.push(`Metadata/EXR (${ checkIds.join(', ') })`);
      }

      // 5. Integration issues: Jitter pattern / authenticity / scale
      const jitterPatternChecks = new Set([
        'jitter.coverage', 'jitter.out_of_range', 'jitter.temporal_window_degeneration',
        'jitter.temporal_window_coverage', 'jitter.temporal_window_centering',
        'jitter.duplicates', 'jitter.phase_length', 'jitter.quadrant_coverage',
        'jitter.repeat_frequency', 'jitter.spacing'
      ]);
      const jitPatFindings = findings.filter(f => jitterPatternChecks.has(String(f.check_id || '')));
      if (jitPatFindings.length > 0) {
        const checkIds = Array.from(new Set(jitPatFindings.map(f => f.check_id)));
        const hasErr = jitPatFindings.some(f => f.severity === 'error');
        if (hasErr) integrationHasError = true;
        const jInfo = seq.jitter || {};
        const details = [];
        if (jInfo.unique_count != null && jInfo.target_phase_length != null && jInfo.unique_count < jInfo.target_phase_length) {
          details.push(`<code>${esc(jInfo.unique_count)}</code> unique samples in phase <code>${esc(jInfo.phase_length)}</code> (target ≥ <code>${esc(jInfo.target_phase_length)}</code>)`);
        }
        if (jInfo.span_pixels && (jInfo.span_pixels.x < 0.5 || jInfo.span_pixels.y < 0.5)) {
          details.push(`span <code>[${Number(jInfo.span_pixels.x).toFixed(3)}, ${Number(jInfo.span_pixels.y).toFixed(3)}]</code> px`);
        }
        if (jInfo.quadrants != null && jInfo.quadrants < 4) {
          details.push(`<code>${esc(jInfo.quadrants)}/4</code> quadrants`);
        }
        if (jInfo.min_window_quadrants != null && jInfo.min_window_quadrants < 4) {
          details.push(`sliding <code>${esc(jInfo.temporal_window_frames || 8)}</code>-frame window min quadrants <code>${esc(jInfo.min_window_quadrants)}/4</code>`);
        }
        integrationItems.push(
          `<strong>Jitter sample pattern ${hasErr ? 'issue' : 'warning'}</strong> (<code>${esc(checkIds.join(', '))}</code>): ${details.length ? details.join(' · ') : esc(jitPatFindings[0].message)}.`
        );
        integrationShort.push(
          jInfo.unique_count != null && jInfo.target_phase_length != null && jInfo.unique_count < jInfo.target_phase_length
            ? `Jitter pattern (${jInfo.unique_count}/${jInfo.target_phase_length} unique)`
            : 'Jitter pattern'
        );
      }

      const jitAuthFindings = findings.filter(f => {
        const cid = String(f.check_id || '');
        return (cid.startsWith('jitter.') && !jitterPatternChecks.has(cid) && cid !== 'jitter.motion_scale.declared') || cid === 'metadata.viewproj.jittered';
      });
      jitAuthFindings.forEach(f => {
        if (f.severity === 'error') integrationHasError = true;
        integrationItems.push(`<strong>Jitter convention / authenticity</strong> (<code>${esc(f.check_id)}</code>): ${esc(f.message)}`);
      });
      if (jitAuthFindings.length > 0) {
        integrationShort.push('Jitter convention');
      }

      // 6. Integration issues: Depth & ViewProjection conventions
      const depthFindings = findings.filter(f => String(f.check_id || '').startsWith('depth.') && f.check_id !== 'depth.reverse_z.inconclusive');
      depthFindings.forEach(f => {
        if (f.severity === 'error') integrationHasError = true;
        const flipHint = f.check_id === 'depth.viewproj_convention.mismatch' ? ' (resolvable at replay via <code>FlipDepth=true</code>)' : '';
        integrationItems.push(`<strong>Depth / ViewProjection convention mismatch</strong> (<code>${esc(f.check_id)}</code>): ${esc(f.message)}${flipHint}`);
        integrationShort.push(
          f.check_id === 'depth.viewproj_convention.mismatch'
            ? 'Depth/VP mismatch (FlipDepth=true)'
            : 'Depth convention mismatch'
        );
      });

      // 7. Integration issues: Motion vector conventions
      const motionFindings = findings.filter(f => String(f.check_id || '').startsWith('motion.'));
      motionFindings.forEach(f => {
        if (f.severity === 'error') integrationHasError = true;
        integrationItems.push(`<strong>Motion vector convention</strong> (<code>${esc(f.check_id)}</code>): ${esc(f.message)}`);
      });
      if (motionFindings.length > 0) {
        integrationShort.push('MV convention');
      }

      // 8. Integration issues: Optical-flow pairing warnings (excluding Visual QA resolved info items)
      const ofWarnFindings = findings.filter(
        f => f.check_id === 'optical_flow.older_pair_better'
          && String(f.severity || '').toLowerCase() !== 'info'
          && !f.resolved_by_visual_qa
      );
      if (ofWarnFindings.length > 0) {
        integrationItems.push(
          `<strong>Optical-flow pairing warning</strong> (<code>optical_flow.older_pair_better</code>): <code>${ofWarnFindings.length}</code> frame(s) have higher warp PSNR for TP1/TM3 than TP1/TM1.`
        );
        integrationShort.push(`OF pairing (${ofWarnFindings.length}f)`);
      }

      return {
        status,
        replayable,
        variantCount,
        sweepAxes,
        framesLabel,
        prefixDesc,
        prefixShort,
        specItems,
        specShort,
        specHasError,
        integrationItems,
        integrationShort,
        integrationHasError,
      };
    }

    const rawData = JSON.parse($('workspace-report-data').textContent);

    // If this is a Batch Root report, ONLY display the Batch Overview section and hide single-dataset sections
    if (rawData.mode === 'batch') {
      const batchValidationOnly = Boolean(rawData.validation_only)
        || ((rawData.children || []).length > 0 && (rawData.children || []).every(c => c.validation_only));
      const batchHideIntCol = (rawData.children || []).length > 0
        && (rawData.children || []).every(c => ((c.stages || {}).integration_validation || 'NOT_RUN') === 'NOT_RUN');
      $('page-title').textContent = batchValidationOnly
        ? `${rawData.workspace_name || 'Batch'} · Dataset Validation Overview`
        : `${rawData.workspace_name || 'Batch'} · Dataset Verification Overview`;
      $('top-nav').hidden = true;
      ['sec-overview', 'sec-dataset', 'sec-compare', 'sec-variants', 'sec-cascade', 'sec-visual-qa', 'sec-findings'].forEach(id => {
        $(id).hidden = true;
      });
      $('sec-batch').hidden = false;
      $('batch-workspace-path').textContent = rawData.workspace || '';
      document.querySelectorAll('#batch-table .batch-int-col').forEach(th => {
        th.hidden = batchHideIntCol;
      });
      document.querySelectorAll('#batch-table .batch-replay-col').forEach(th => {
        th.hidden = batchValidationOnly;
      });

      const tbody = $('batch-tbody');
      tbody.innerHTML = '';
      const cardsContainer = $('batch-cards-container');
      cardsContainer.innerHTML = '';

      const shortDatasetName = (datasetPath, fallbackName) => {
        const raw = String(datasetPath || '').replace(/[\\/]+$/, '');
        if (!raw) return String(fallbackName || '—');
        const parts = raw.split(/[\\/]/).filter(Boolean);
        return parts.length ? parts[parts.length - 1] : String(fallbackName || raw);
      };

      (rawData.children || []).forEach(child => {
        const childStages = child.stages || {};
        const childStageDetails = child.stage_details || {};
        const specDet = childStageDetails.dataset_spec_check || {};
        const intDet = childStageDetails.integration_validation || {};
        const specSt = childStages.dataset_spec_check || 'NOT_RUN';
        const intSt = childStages.integration_validation || 'NOT_RUN';
        const replaySt = childStages.dataset_replay || 'NOT_RUN';
        const videoSt = childStages.video_generation || 'NOT_RUN';
        const passVars = (child.variants || []).filter(v => v.status === 'PASS').length;
        const totalVars = (child.variants || []).length;
        const childHref = safeRelReportHref(child.relative_report_path);
        const shortName = shortDatasetName(child.dataset, child.workspace_name);
        const tr = document.createElement('tr');
        tr.innerHTML = `
          <td title="${esc(child.dataset || child.workspace_name)}"><code>${esc(shortName)}</code></td>
          <td><code>${esc(child.sample || '—')}</code> / <code>${esc(child.profile || '—')}</code></td>
          <td><code>${esc(child.sequence)}</code> / <code>${esc(child.scale)}</code></td>
          <td><span class="badge ${statusClass(specSt)}">${esc(specSt)}</span>
              <small style="color:var(--muted)">(${esc(specDet.errors ?? 0)}E, ${esc(specDet.warnings ?? 0)}W)</small></td>
          <td class="batch-int-col"${batchHideIntCol ? ' hidden' : ''}><span class="badge ${statusClass(intSt)}">${esc(intSt)}</span>
              <small style="color:var(--muted)">(${esc(intDet.errors ?? 0)}E, ${esc(intDet.warnings ?? 0)}W)</small></td>
          <td class="batch-replay-col"${batchValidationOnly ? ' hidden' : ''}><span class="badge ${statusClass(replaySt)}">${esc(replaySt)}</span>
              <small style="color:var(--muted)">(${passVars}/${totalVars} PASS)</small></td>
          <td class="batch-replay-col"${batchValidationOnly ? ' hidden' : ''}><span class="badge ${statusClass(videoSt)}">${esc(videoSt)}</span></td>
          <td>
            ${childHref ? `<a class="btn-sm btn-primary" style="display:inline-flex;align-items:center;text-decoration:none;" href="${esc(childHref)}">Open Report →</a>` : '—'}
          </td>
        `;
        tbody.appendChild(tr);

        const { seqObj, parameters: pr } = resolveSequenceParameters(child.pre_validation, child.sequence);
        const concl = analyzeValidationConclusion(child.pre_validation, seqObj, pr);
        let replayableValHtml = '<span class="badge">NOT_RUN</span>';
        let specValHtml = '<span class="badge">NOT_RUN</span>';
        let integrationValHtml = '<span class="badge">NOT_RUN</span>';
        let sweepValHtml = '<span class="badge">—</span>';
        if (concl) {
          if (!concl.replayable) {
            const blkIds = ((child.pre_validation && Array.isArray(child.pre_validation.blocking_findings))
              ? child.pre_validation.blocking_findings
              : []).map(b => b && b.check_id).filter(Boolean);
            const blkDetail = blkIds.length ? blkIds.map(id => `<code>${esc(id)}</code>`).join(', ') : 'Dataset Spec Check failed';
            replayableValHtml = `<span class="param-item-detail">${blkDetail}</span><span class="badge fail">No</span>`;
          } else if (concl.prefixShort) {
            replayableValHtml = `<code>${esc(concl.prefixShort)}</code><span class="badge warn">Yes (Prefix)</span>`;
          } else {
            replayableValHtml = `<code>${esc(concl.framesLabel)}</code><span class="badge pass">Yes</span>`;
          }

          if (concl.specShort.length === 0) {
            specValHtml = `<span class="param-item-detail">No violations</span><span class="badge pass">Pass</span>`;
          } else {
            const specCls = concl.specHasError ? 'fail' : 'warn';
            const specBadge = `${concl.specShort.length} ${concl.specHasError ? (concl.specShort.length > 1 ? 'issues' : 'issue') : (concl.specShort.length > 1 ? 'warnings' : 'warning')}`;
            specValHtml = `<span class="param-item-detail">${esc(concl.specShort.join(' · '))}</span><span class="badge ${specCls}">${esc(specBadge)}</span>`;
          }

          if (concl.integrationShort.length === 0) {
            integrationValHtml = `<span class="param-item-detail">No issues detected</span><span class="badge pass">Pass</span>`;
          } else {
            const intCls = concl.integrationHasError ? 'fail' : 'warn';
            const intBadge = `${concl.integrationShort.length} ${concl.integrationHasError ? (concl.integrationShort.length > 1 ? 'issues' : 'issue') : (concl.integrationShort.length > 1 ? 'warnings' : 'warning')}`;
            integrationValHtml = `<span class="param-item-detail">${esc(concl.integrationShort.join(' · '))}</span><span class="badge ${intCls}">${esc(intBadge)}</span>`;
          }

          const sweepCount = concl.variantCount || totalVars || 1;
          const sweepDetail = concl.sweepAxes.length > 0 ? concl.sweepAxes.length + ' axis sweep: ' + concl.sweepAxes.join(', ') : 'All parameters locked';
          const replayBadge = totalVars > 0
            ? `<span class="badge ${statusClass(replaySt)}">${passVars}/${totalVars} replayed</span>`
            : '';
          sweepValHtml = `<span class="param-item-detail">${esc(sweepDetail)}</span><span class="badge accent">${esc(sweepCount)} variant${sweepCount === 1 ? '' : 's'}</span>${replayBadge}`;
        }
        const cardLinkLabel = Boolean(child.validation_only)
          ? 'View Dataset Validation Report →'
          : 'View Full Interactive Report &amp; Variant Comparison →';
        const card = document.createElement('div');
        card.className = 'param-card';
        card.innerHTML = `
          <div class="param-card-top">
            <span class="param-card-title">${esc(child.workspace_name || shortName)}</span>
            <span class="badge accent">${esc(child.sample || '—')} · ${esc(child.scale || 'x2')}</span>
          </div>
          <div class="param-card-path">
            <span class="param-path-label">Path</span>
            <code>${esc(child.dataset || '—')}</code>
          </div>
          <div class="param-card-grid">
            <div class="param-item">
              <span class="param-item-label">Replayable</span>
              <span class="param-item-val">${replayableValHtml}</span>
            </div>
            <div class="param-item">
              <span class="param-item-label">Dataset Spec</span>
              <span class="param-item-val">${specValHtml}</span>
            </div>
            <div class="param-item">
              <span class="param-item-label">Integration</span>
              <span class="param-item-val">${integrationValHtml}</span>
            </div>
            <div class="param-item">
              <span class="param-item-label">Variant Sweep</span>
              <span class="param-item-val">${sweepValHtml}</span>
            </div>
          </div>
          <div class="param-card-footer">
            ${childHref ? `<a href="${esc(childHref)}" style="font-weight:600;">${cardLinkLabel}</a>` : ''}
          </div>
        `;
        cardsContainer.appendChild(card);
      });
      return;
    }

    const activeReport = rawData;

    // Navigation jump helper (used by top nav and clickable pipeline stage cards)
    function jumpToSection(sectionId) {
      document.querySelectorAll('.nav-tab').forEach(b => {
        b.classList.toggle('active', b.dataset.jump === sectionId);
      });
      const target = $(sectionId);
      if (target) target.scrollIntoView({ behavior: 'smooth', block: 'start' });
    }
    document.querySelectorAll('[data-jump]').forEach(btn => {
      btn.addEventListener('click', () => jumpToSection(btn.dataset.jump));
    });

    // Modal helper
    function openModal(title, content) {
      $('modal-title').textContent = title;
      $('modal-pre').textContent = content || 'No content available.';
      $('modal-backdrop').hidden = false;
    }
    $('modal-close').addEventListener('click', () => { $('modal-backdrop').hidden = true; });
    $('modal-backdrop').addEventListener('click', e => {
      if (e.target === $('modal-backdrop')) $('modal-backdrop').hidden = true;
    });

    // Pure-JS OpenEXR decoder + Pixel Comparison inside Web Worker
    const workerCode = `
      const MAX_IMAGE_PIXELS = __MAX_IMAGE_PIXELS__;
      const HALF_TO_FLOAT = (() => {
        const table = new Float32Array(65536);
        const intBuf = new Uint32Array(1);
        const floatView = new Float32Array(intBuf.buffer);
        for (let h = 0; h < 65536; h++) {
          const s = (h & 0x8000) << 16;
          let e = (h >> 10) & 0x1f;
          let m = h & 0x03ff;
          if (e === 0) {
            if (m === 0) intBuf[0] = s;
            else {
              while ((m & 0x0400) === 0) { m <<= 1; e -= 1; }
              e += 1; m &= ~0x0400;
              intBuf[0] = s | ((e + 112) << 23) | (m << 13);
            }
          } else if (e === 31) {
            intBuf[0] = s | 0x7f800000 | (m << 13);
          } else {
            intBuf[0] = s | ((e + 112) << 23) | (m << 13);
          }
          table[h] = floatView[0];
        }
        return table;
      })();

      async function inflateZlib(uint8Slice) {
        const ds = new DecompressionStream('deflate');
        const stream = new Blob([uint8Slice]).stream().pipeThrough(ds);
        return new Uint8Array(await new Response(stream).arrayBuffer());
      }

      async function decodeExrArrayBuffer(arrayBuffer) {
        const bytes = new Uint8Array(arrayBuffer);
        const view = new DataView(arrayBuffer);
        if (bytes.byteLength < 8 || view.getUint32(0, true) !== 0x01312f76) {
          throw new Error('Invalid OpenEXR header.');
        }
        const versionField = view.getUint32(4, true);
        if (versionField & (0x200 | 0x800 | 0x1000)) {
          throw new Error('Tiled, deep, or multi-part EXR is not supported.');
        }
        let pos = 8;
        const dec = new TextDecoder();
        const readStr = () => {
          let end = pos;
          while (end < bytes.length && bytes[end] !== 0) end++;
          const s = dec.decode(bytes.subarray(pos, end));
          pos = end + 1;
          return s;
        };
        let compression = 0;
        let dataWindow = null;
        const channels = [];
        while (pos < bytes.length) {
          const name = readStr();
          if (!name) break;
          readStr();
          if (pos + 4 > bytes.length) {
            throw new Error('Truncated EXR header attribute.');
          }
          const size = view.getInt32(pos, true);
          pos += 4;
          const valStart = pos;
          if (size < 0 || valStart + size > bytes.length) {
            throw new Error('Invalid EXR header attribute size.');
          }
          if (name === 'compression') {
            if (size < 1) throw new Error('Invalid EXR compression attribute.');
            compression = bytes[valStart];
          } else if (name === 'dataWindow') {
            if (size < 16) throw new Error('Invalid EXR dataWindow attribute.');
            dataWindow = [
              view.getInt32(valStart, true),
              view.getInt32(valStart + 4, true),
              view.getInt32(valStart + 8, true),
              view.getInt32(valStart + 12, true),
            ];
          } else if (name === 'channels') {
            let cp = valStart;
            const cEnd = valStart + size;
            while (cp < cEnd && bytes[cp] !== 0) {
              let ne = cp;
              while (ne < cEnd && bytes[ne] !== 0) ne++;
              if (ne >= cEnd || ne + 1 + 16 > cEnd) {
                throw new Error('Truncated EXR channel descriptor.');
              }
              const cname = dec.decode(bytes.subarray(cp, ne));
              cp = ne + 1;
              const ptype = view.getInt32(cp, true);
              const xSamp = view.getInt32(cp + 8, true);
              const ySamp = view.getInt32(cp + 12, true);
              if ((ptype !== 1 && ptype !== 2) || xSamp !== 1 || ySamp !== 1) {
                throw new Error('Only full-resolution HALF or FLOAT EXR channels are supported.');
              }
              channels.push({ name: cname, pixelType: ptype, bytesPerSample: ptype === 1 ? 2 : 4 });
              cp += 16;
            }
          }
          pos = valStart + size;
        }
        if (!dataWindow || !channels.length) throw new Error('Missing EXR dataWindow or channels.');
        if (![0, 2, 3].includes(compression)) {
          throw new Error('Unsupported EXR compression (' + compression + ').');
        }
        const width = dataWindow[2] - dataWindow[0] + 1;
        const height = dataWindow[3] - dataWindow[1] + 1;
        if (width < 1 || height < 1 || width > Math.floor(MAX_IMAGE_PIXELS / height)) {
          throw new Error('Image dimensions out of bounds.');
        }
        const linesPerBlock = compression === 3 ? 16 : 1;
        const numBlocks = Math.ceil(height / linesPerBlock);
        if (pos + numBlocks * 8 > bytes.length) {
          throw new Error('Truncated EXR scanline offset table.');
        }
        const offsets = new Array(numBlocks);
        for (let i = 0; i < numBlocks; i++) {
          offsets[i] = Number(view.getBigUint64(pos, true));
          pos += 8;
        }
        const idxR = channels.findIndex(c => c.name === 'R');
        const idxG = channels.findIndex(c => c.name === 'G');
        const idxB = channels.findIndex(c => c.name === 'B');
        const idxY = channels.findIndex(c => c.name === 'Y');
        const hasRGB = idxR !== -1 && idxG !== -1 && idxB !== -1;
        if (!hasRGB && idxY === -1) throw new Error('EXR needs R/G/B or Y channels.');
        const scanlineBytes = channels.reduce((s, c) => s + width * c.bytesPerSample, 0);
        const rgb = new Float32Array(width * height * 3);

        await Promise.all(offsets.map(async off => {
          if (off < 0 || off + 8 > bytes.length) {
            throw new Error('Truncated EXR scanline block.');
          }
          const yStart = view.getInt32(off, true) - dataWindow[1];
          const packedSize = view.getInt32(off + 4, true);
          if (yStart < 0 || yStart >= height || packedSize < 0 || off + 8 + packedSize > bytes.length) {
            throw new Error('Invalid EXR scanline block bounds.');
          }
          const blockLines = Math.min(linesPerBlock, height - yStart);
          const expectedBytes = blockLines * scanlineBytes;
          const rawSlice = bytes.subarray(off + 8, off + 8 + packedSize);
          let blockBuf;
          if (compression === 0 || packedSize === expectedBytes) {
            if (rawSlice.byteLength !== expectedBytes) {
              throw new Error('Uncompressed EXR scanline block size mismatch.');
            }
            blockBuf = rawSlice;
          } else {
            const inflated = await inflateZlib(rawSlice);
            if (inflated.length !== expectedBytes) {
              throw new Error('Decompressed EXR scanline block size mismatch.');
            }
            for (let i = 1; i < inflated.length; i++) {
              inflated[i] = (inflated[i - 1] + inflated[i] - 128) & 0xff;
            }
            blockBuf = new Uint8Array(inflated.length);
            const half = (inflated.length + 1) >> 1;
            for (let i = 0; i < half; i++) {
              blockBuf[i * 2] = inflated[i];
              if (i * 2 + 1 < blockBuf.length) blockBuf[i * 2 + 1] = inflated[half + i];
            }
          }
          const blockView = new DataView(blockBuf.buffer, blockBuf.byteOffset, blockBuf.byteLength);
          let ptr = 0;
          for (let ly = 0; ly < blockLines; ly++) {
            const y = yStart + ly;
            for (let ci = 0; ci < channels.length; ci++) {
              const ch = channels[ci];
              if (hasRGB && (ci === idxR || ci === idxG || ci === idxB)) {
                const comp = ci === idxR ? 0 : (ci === idxG ? 1 : 2);
                let outIdx = y * width * 3 + comp;
                if (ch.pixelType === 2) {
                  for (let x = 0; x < width; x++, outIdx += 3) rgb[outIdx] = blockView.getFloat32(ptr + x * 4, true);
                } else {
                  for (let x = 0; x < width; x++, outIdx += 3) rgb[outIdx] = HALF_TO_FLOAT[blockView.getUint16(ptr + x * 2, true)];
                }
              } else if (!hasRGB && ci === idxY) {
                let outIdx = y * width * 3;
                if (ch.pixelType === 2) {
                  for (let x = 0; x < width; x++, outIdx += 3) {
                    const v = blockView.getFloat32(ptr + x * 4, true);
                    rgb[outIdx] = rgb[outIdx + 1] = rgb[outIdx + 2] = v;
                  }
                } else {
                  for (let x = 0; x < width; x++, outIdx += 3) {
                    const v = HALF_TO_FLOAT[blockView.getUint16(ptr + x * 2, true)];
                    rgb[outIdx] = rgb[outIdx + 1] = rgb[outIdx + 2] = v;
                  }
                }
              }
              ptr += width * ch.bytesPerSample;
            }
          }
        }));
        return {
          pixels: rgb,
          meta: { format: 'EXR', linear: true, origin: [dataWindow[0], dataWindow[1]], width, height, channels: 'RGB' }
        };
      }

      function computeDifferences(a, b) {
        const differences = new Float64Array(a.length / 3);
        let maximum = 0, sum = 0, invalid = 0;
        for (let p = 0, i = 0; p < differences.length; p++, i += 3) {
          let delta = 0, valid = true;
          for (let c = 0; c < 3; c++) {
            if (!Number.isFinite(a[i + c]) || !Number.isFinite(b[i + c])) valid = false;
            else delta = Math.max(delta, Math.abs(a[i + c] - b[i + c]));
          }
          if (!valid) { differences[p] = Infinity; invalid++; }
          else { differences[p] = delta; maximum = Math.max(maximum, delta); sum += delta; }
        }
        return {differences, invalid, maximum: invalid ? Infinity : maximum,
          mean: invalid ? Infinity : sum / differences.length};
      }

      function toCompareSpacePixels(source, compareSpace) {
        const pixels = source.pixels;
        const meta = source.meta || {};
        const cs = meta.colorSpace || '';
        if (!cs || !meta.linear) return pixels;
        const exp = (meta.sceneGain && meta.sceneGain > 0) ? meta.sceneGain : (meta.reinhardExposure || 1.0);
        const sample = meta.sample || 'nss';
        const out = new Float32Array(pixels.length);
        if (compareSpace === 'linear') {
          if (cs === 'reinhard_tonemapped') {
            for (let i = 0; i < pixels.length; i++) {
              const v = pixels[i];
              if (!Number.isFinite(v)) { out[i] = v; continue; }
              const c = Math.max(0, Math.min(0.996, v));
              out[i] = c / (1.0 - c);
            }
            return out;
          }
          if (cs === 'linear_hdr') {
            for (let i = 0; i < pixels.length; i++) {
              out[i] = pixels[i] * exp;
            }
            return out;
          }
          return pixels;
        }
        // compareSpace === 'tonemapped' (default matched space)
        if (cs === 'linear_hdr') {
          if (sample === 'nfru') {
            for (let i = 0; i < pixels.length; i++) {
              const v = pixels[i];
              if (!Number.isFinite(v)) { out[i] = v; continue; }
              const s = Math.max(0, v * exp);
              out[i] = s / (1.0 + s);
            }
            return out;
          }
          for (let i = 0; i < pixels.length; i += 3) {
            const r = Math.max(0, pixels[i] * exp);
            const g = Math.max(0, pixels[i + 1] * exp);
            const b = Math.max(0, pixels[i + 2] * exp);
            const luma = 0.2126 * r + 0.7152 * g + 0.0722 * b;
            const denom = 1.0 + Math.max(0, luma);
            out[i] = Number.isFinite(pixels[i]) ? r / denom : pixels[i];
            out[i + 1] = Number.isFinite(pixels[i + 1]) ? g / denom : pixels[i + 1];
            out[i + 2] = Number.isFinite(pixels[i + 2]) ? b / denom : pixels[i + 2];
          }
          return out;
        }
        return pixels;
      }

      function displayPixels(source, config) {
        const {width, height, linear, sceneGain, colorSpace} = source.meta;
        const output = new Uint8ClampedArray(width * height * 4);
        const compareSpace = config.colorSpace || 'tonemapped';
        const srcPixels = colorSpace ? toCompareSpacePixels(source, compareSpace) : source.pixels;
        const baseGain = (!colorSpace && config.transfer === 'auto' && linear && sceneGain > 0) ? sceneGain : 1.0;
        const gain = baseGain * (2 ** config.exposure);
        const useLinear = config.transfer === 'linear' || (config.transfer === 'auto' && linear);
        for (let y = 0; y < height; y++) {
          const sourceY = config.vflip ? height - 1 - y : y;
          for (let x = 0; x < width; x++) {
            const i = (sourceY * width + x) * 3, o = (y * width + x) * 4;
            for (let c = 0; c < 3; c++) {
              let value = srcPixels[i + c] * gain;
              value = Number.isNaN(value) ? 0 : Math.min(1, Math.max(0, value));
              if (useLinear) value = value <= 0.0031308 ? 12.92 * value : 1.055 * value ** (1 / 2.4) - 0.055;
              output[o + c] = Math.round(value * 255);
            }
            output[o + 3] = 255;
          }
        }
        return output;
      }

      function renderDifference(comparison, preview, width, height, config) {
        const output = new Uint8ClampedArray(width * height * 4);
        let changed = 0;
        for (let y = 0; y < height; y++) {
          const sourceY = config.vflip ? height - 1 - y : y;
          for (let x = 0; x < width; x++) {
            const p = sourceY * width + x, o = (y * width + x) * 4;
            if (comparison.differences[p] > config.threshold) { output[o] = 255; changed++; }
            else if (config.mode === 'overlay') {
              const gray = Math.round((preview[o] * 0.2126 + preview[o + 1] * 0.7152 + preview[o + 2] * 0.0722) * 0.6);
              output[o] = output[o + 1] = output[o + 2] = gray;
            }
            output[o + 3] = 255;
          }
        }
        return {output, changed};
      }

      const sources = {};
      const slotVersions = { a: 0, b: 0 };
      let comparison = null;
      let comparisonSpaceKey = null;

      function emitRender(config, revision, forceSlot) {
        const renders = {}, transfers = [];
        const compareSpace = config.colorSpace || 'tonemapped';
        const key = JSON.stringify([config.exposure, config.transfer, config.vflip, compareSpace]);
        for (const slot of ['a', 'b']) {
          const source = sources[slot];
          if (!source) continue;
          if (source.previewKey !== key || forceSlot === slot) {
            source.preview = displayPixels(source, config);
            source.previewKey = key;
            const buffer = source.preview.slice().buffer;
            renders[slot] = {
              width: source.meta.width,
              height: source.meta.height,
              version: source.meta.version,
              meta: source.meta,
              buffer
            };
            transfers.push(buffer);
          }
        }
        let stats = null, error = null;
        if (sources.a && sources.b) {
          const a = sources.a.meta, b = sources.b.meta;
          if (a.width !== b.width || a.height !== b.height) {
            error = 'Dimension mismatch: A is ' + a.width + '×' + a.height + ', B is ' + b.width + '×' + b.height + '.';
          } else if (a.origin[0] !== b.origin[0] || a.origin[1] !== b.origin[1]) {
            error = 'EXR dataWindow origin mismatch: A (' + a.origin + '), B (' + b.origin + ').';
          } else {
            if (!comparison || comparisonSpaceKey !== compareSpace) {
              const pixA = a.colorSpace ? toCompareSpacePixels(sources.a, compareSpace) : sources.a.pixels;
              const pixB = b.colorSpace ? toCompareSpacePixels(sources.b, compareSpace) : sources.b.pixels;
              comparison = computeDifferences(pixA, pixB);
              comparisonSpaceKey = compareSpace;
            }
            if (!sources.a.preview) sources.a.preview = displayPixels(sources.a, config);
            const {output, changed} = renderDifference(comparison, sources.a.preview, a.width, a.height, config);
            renders.diff = {
              width: a.width, height: a.height,
              versionA: a.version, versionB: b.version,
              buffer: output.buffer
            };
            transfers.push(output.buffer);
            stats = {
              changed, total: a.width * a.height,
              maximum: comparison.maximum, mean: comparison.mean,
              invalid: comparison.invalid,
              versionA: a.version, versionB: b.version
            };
          }
        }
        self.postMessage({type: 'render', revision, renders, stats, error}, transfers);
      }

      self.onmessage = async ({data}) => {
        if (data.type === 'clear') {
          slotVersions[data.slot] = (slotVersions[data.slot] || 0) + 1;
          delete sources[data.slot];
          comparison = null;
          return;
        }
        if (data.type === 'probe') {
          const result = {type: 'probe', id: data.id, x: data.x, y: data.y};
          for (const slot of ['a', 'b']) {
            const source = sources[slot];
            if (source && data.x < source.meta.width && data.y < source.meta.height) {
              const i = (data.y * source.meta.width + data.x) * 3;
              result[slot] = Array.from(source.pixels.subarray(i, i + 3));
            }
          }
          self.postMessage(result);
          return;
        }
        if (data.type === 'load_exr_bytes') {
          const reqVersion = data.version;
          slotVersions[data.slot] = reqVersion;
          try {
            const decoded = await decodeExrArrayBuffer(data.buffer);
            if (slotVersions[data.slot] !== reqVersion) return;
            decoded.meta.version = reqVersion;
            decoded.meta.sceneGain = data.sceneGain || 1.0;
            if (data.colorSpace) decoded.meta.colorSpace = data.colorSpace;
            if (data.sample) decoded.meta.sample = data.sample;
            if (data.reinhardExposure) decoded.meta.reinhardExposure = data.reinhardExposure;
            sources[data.slot] = { pixels: decoded.pixels, meta: decoded.meta };
            comparison = null;
            comparisonSpaceKey = null;
            emitRender(data.config, data.revision, data.slot);
          } catch (err) {
            if (slotVersions[data.slot] !== reqVersion) return;
            self.postMessage({ type: 'slot_error', slot: data.slot, version: reqVersion, error: err.message || String(err) });
          }
          return;
        }
        if (data.type === 'load') {
          slotVersions[data.slot] = data.meta && data.meta.version != null ? data.meta.version : (slotVersions[data.slot] || 0) + 1;
          sources[data.slot] = {pixels: new Float32Array(data.buffer), meta: data.meta};
          comparison = null;
          emitRender(data.config, data.revision, data.slot);
          return;
        }
        if (data.type === 'render') {
          emitRender(data.config, data.revision, null);
        }
      };
    `;
    const worker = new Worker(URL.createObjectURL(new Blob([workerCode], { type: 'text/javascript' })));

    // State for Image Compare & Variant Compare
    const icSlots = ['a', 'b', 'diff'];
    const icMetadata = {}, icTickets = { a: 0, b: 0 }, icPending = new Set();
    let icRevision = 0, icScale = 1, icFitMode = true, icLocked = false, icProbeID = 0;
    let icReady = false, icSelected = null, icSyncFrame = null;
    let icConfig = { threshold: 0.01, exposure: 0, transfer: 'auto', colorSpace: 'tonemapped', vflip: false, mode: 'overlay' };
    let compareColorSpace = 'tonemapped';
    const minZoom = 0.01, maxZoom = 16;
    let serverAvailable = false;
    let serverVariants = new Set();
    let localMediaAvailable = false;
    let currentFrameIdx = 0;
    let variantA = null, variantB = null;

    const fmtNum = v => Number.isNaN(v) ? 'NaN' : !Number.isFinite(v) ? (v < 0 ? '−∞' : '∞') : Number(v.toPrecision(6)).toString();
    const fmtTriplet = vals => vals ? vals.map(fmtNum).join(' / ') : '—';

    function icSetMessage(text) {
      $('ic-message').textContent = text || '';
      $('ic-message').hidden = !text;
    }
    function icClearDiff() {
      icReady = false;
      $('ic-export').disabled = true;
      $('ic-canvas-diff').hidden = true;
      $('ic-empty-diff').hidden = false;
      ['ic-changed', 'ic-percent', 'ic-maximum', 'ic-mean'].forEach(id => { $(id).textContent = '—'; });
    }
    function icResetProbe() {
      icLocked = false; icSelected = null; icProbeID++;
      $('ic-unlock').hidden = true;
      $('ic-coordinate').textContent = 'Move mouse over image · Click to lock coordinate';
      ['ic-pixel-a', 'ic-pixel-b', 'ic-pixel-delta', 'ic-pixel-max'].forEach(id => { $(id).textContent = '—'; });
      icSlots.forEach(s => $(`ic-view-${s}`).querySelector('.ic-crosshair').hidden = true);
    }
    function icUpdate() {
      if (icPending.size) return;
      $('ic-status').textContent = 'Updating comparison…';
      $('ic-export').disabled = true;
      worker.postMessage({ type: 'render', revision: ++icRevision, config: icConfig });
      if (icSelected) icProbe(icSelected.x, icSelected.y);
    }
    function icSettingsChanged() {
      const threshold = Number($('ic-threshold').value), exposure = Number($('ic-exposure').value);
      if (!Number.isFinite(threshold) || threshold < 0) return;
      if (!Number.isFinite(exposure) || exposure < -20 || exposure > 20) return;
      $('ic-threshold-slider').value = Math.min(1, threshold);
      const nextCs = ($('ic-color-space') && $('ic-color-space').value) || compareColorSpace || 'tonemapped';
      icConfig = {
        threshold, exposure,
        transfer: $('ic-transfer').value,
        colorSpace: nextCs,
        vflip: $('ic-vflip').checked,
        mode: $('ic-diff-mode').value
      };
      if (compareColorSpace !== nextCs) {
        setCompareColorSpace(nextCs, false);
      }
      icUpdate();
    }
    ['ic-threshold', 'ic-exposure', 'ic-transfer', 'ic-color-space', 'ic-vflip', 'ic-diff-mode'].forEach(id => {
      const el = $(id);
      if (el) el.addEventListener('input', icSettingsChanged);
    });
    $('ic-threshold-slider').addEventListener('input', () => {
      $('ic-threshold').value = $('ic-threshold-slider').value;
      icSettingsChanged();
    });

    function icResizeViews(anchor) {
      if (icFitMode) {
        const cands = ['a', 'b'].filter(s => icMetadata[s]).map(s => {
          const view = $(`ic-view-${s}`), meta = icMetadata[s];
          if (!view.clientWidth || !view.clientHeight) return 1;
          return Math.min(view.clientWidth / meta.width, view.clientHeight / meta.height);
        });
        icScale = cands.length ? Math.min(...cands, 1) : 1;
      }
      icSlots.forEach(s => {
        const canvas = $(`ic-canvas-${s}`);
        if (!canvas.width || !canvas.height) return;
        canvas.style.width = `${canvas.width * icScale}px`;
        canvas.style.height = `${canvas.height * icScale}px`;
      });
      if (anchor) {
        icSlots.forEach(s => {
          const view = $(`ic-view-${s}`);
          view.scrollLeft = anchor.x * icScale - view.clientWidth * anchor.rx;
          view.scrollTop = anchor.y * icScale - view.clientHeight * anchor.ry;
        });
      }
      const pct = `${Math.round(icScale * 100)}%`;
      $('ic-zoom-value').textContent = pct;
      $('ic-zoom-slider').value = String(Math.round(Math.log(icScale / minZoom) / Math.log(maxZoom / minZoom) * 1000));
      if (icSelected) icDrawCrosshair(icSelected.x, icSelected.y);
    }

    $('ic-fit').addEventListener('click', () => { icFitMode = true; $('ic-zoom').value = 'fit'; icResizeViews(); });
    $('ic-zoom').addEventListener('change', () => {
      if ($('ic-zoom').value === 'fit') { icFitMode = true; icResizeViews(); }
      else { icFitMode = false; icScale = Number($('ic-zoom').value); icResizeViews(); }
    });
    $('ic-zoom-slider').addEventListener('input', () => {
      icFitMode = false;
      $('ic-zoom').value = 'custom';
      icScale = minZoom * (maxZoom / minZoom) ** (Number($('ic-zoom-slider').value) / 1000);
      icResizeViews();
    });

    icSlots.forEach(slot => {
      const view = $(`ic-view-${slot}`);
      view.addEventListener('scroll', () => {
        if (icSyncFrame) return;
        icSyncFrame = requestAnimationFrame(() => {
          icSyncFrame = null;
          icSlots.forEach(other => {
            if (other !== slot) {
              $(`ic-view-${other}`).scrollLeft = view.scrollLeft;
              $(`ic-view-${other}`).scrollTop = view.scrollTop;
            }
          });
        });
      });
      view.addEventListener('wheel', e => {
        if (!(e.ctrlKey || e.metaKey)) return;
        e.preventDefault();
        const rect = view.getBoundingClientRect();
        const rx = (e.clientX - rect.left) / view.clientWidth;
        const ry = (e.clientY - rect.top) / view.clientHeight;
        const x = (view.scrollLeft + (e.clientX - rect.left)) / icScale;
        const y = (view.scrollTop + (e.clientY - rect.top)) / icScale;
        icFitMode = false;
        $('ic-zoom').value = 'custom';
        const factor = Math.exp(-Math.max(-100, Math.min(100, e.deltaY)) * 0.0015);
        icScale = Math.min(maxZoom, Math.max(minZoom, icScale * factor));
        icResizeViews({ x, y, rx, ry });
      }, { passive: false });
    });

    function icDrawCrosshair(x, y) {
      const refMeta = icMetadata.a || icMetadata.b;
      if (!refMeta) return;
      const dispY = icConfig.vflip ? refMeta.height - 1 - y : y;
      const size = Math.max(4, icScale);
      icSlots.forEach(s => {
        const ch = $(`ic-view-${s}`).querySelector('.ic-crosshair');
        ch.hidden = false;
        ch.style.left = `${x * icScale}px`;
        ch.style.top = `${dispY * icScale}px`;
        ch.style.width = `${size}px`;
        ch.style.height = `${size}px`;
      });
    }
    function icProbe(x, y) {
      const refMeta = icMetadata.a || icMetadata.b;
      if (!refMeta || x < 0 || y < 0 || x >= refMeta.width || y >= refMeta.height) return;
      icSelected = { x, y };
      icDrawCrosshair(x, y);
      worker.postMessage({ type: 'probe', id: ++icProbeID, x, y });
    }
    icSlots.forEach(slot => {
      const canvas = $(`ic-canvas-${slot}`);
      const getCoord = e => {
        const refMeta = icMetadata.a || icMetadata.b;
        if (!refMeta) return null;
        const rect = canvas.getBoundingClientRect();
        const x = Math.floor((e.clientX - rect.left) / rect.width * refMeta.width);
        const rawY = Math.floor((e.clientY - rect.top) / rect.height * refMeta.height);
        const y = icConfig.vflip ? refMeta.height - 1 - rawY : rawY;
        return { x, y };
      };
      canvas.addEventListener('mousemove', e => {
        if (icLocked) return;
        const pt = getCoord(e);
        if (pt) icProbe(pt.x, pt.y);
      });
      canvas.addEventListener('click', e => {
        const pt = getCoord(e);
        if (!pt) return;
        icLocked = !icLocked;
        $('ic-unlock').hidden = !icLocked;
        icProbe(pt.x, pt.y);
      });
    });
    $('ic-unlock').addEventListener('click', icResetProbe);

    // Worker message handler: per-slot version check avoids dropping Panel A when Panel B is queued right after
    worker.onmessage = ({ data }) => {
      if (data.type === 'probe') {
        if (data.id !== icProbeID) return;
        $('ic-coordinate').textContent = `(${data.x}, ${data.y})${icLocked ? ' · Locked' : ''}`;
        $('ic-pixel-a').textContent = fmtTriplet(data.a);
        $('ic-pixel-b').textContent = fmtTriplet(data.b);
        if (data.a && data.b) {
          const deltas = [0, 1, 2].map(i => Math.abs(data.a[i] - data.b[i]));
          $('ic-pixel-delta').textContent = fmtTriplet(deltas);
          $('ic-pixel-max').textContent = fmtNum(Math.max(...deltas));
        }
        return;
      }
      if (data.type === 'slot_error') {
        if (data.version === icTickets[data.slot]) {
          icPending.delete(data.slot);
          $(`ic-meta-${data.slot}`).textContent = 'Decode failed';
          icSetMessage(`Slot ${data.slot.toUpperCase()}: ${data.error}`);
        }
        return;
      }
      if (data.type !== 'render') return;

      for (const slot of ['a', 'b']) {
        const r = data.renders[slot];
        if (!r || r.version !== icTickets[slot]) continue;
        icPending.delete(slot);
        if (r.meta) {
          icMetadata[slot] = r.meta;
          $(`ic-meta-${slot}`).textContent = `${r.meta.width} × ${r.meta.height} · ${r.meta.format} · ${r.meta.linear ? 'Float32 RGB' : '8-bit RGB'}`;
        }
        const canvas = $(`ic-canvas-${slot}`);
        canvas.width = r.width;
        canvas.height = r.height;
        canvas.getContext('2d').putImageData(new ImageData(new Uint8ClampedArray(r.buffer), r.width, r.height), 0, 0);
        canvas.hidden = false;
        $(`ic-empty-${slot}`).hidden = true;
      }

      const diffRender = data.renders.diff;
      if (diffRender && diffRender.versionA === icTickets.a && diffRender.versionB === icTickets.b) {
        const canvas = $('ic-canvas-diff');
        canvas.width = diffRender.width;
        canvas.height = diffRender.height;
        canvas.getContext('2d').putImageData(new ImageData(new Uint8ClampedArray(diffRender.buffer), diffRender.width, diffRender.height), 0, 0);
        canvas.hidden = false;
        $('ic-empty-diff').hidden = true;
      }

      icResizeViews();
      if (data.error) icSetMessage(data.error);

      if (data.stats && data.stats.versionA === icTickets.a && data.stats.versionB === icTickets.b) {
        icSetMessage(null);
        icReady = true;
        $('ic-export').disabled = false;
        $('ic-changed').textContent = data.stats.changed.toLocaleString();
        $('ic-percent').textContent = `${(data.stats.changed / data.stats.total * 100).toFixed(4)}%`;
        $('ic-maximum').textContent = fmtNum(data.stats.maximum);
        $('ic-mean').textContent = fmtNum(data.stats.mean);
        $('ic-status').textContent = data.stats.invalid
          ? `Warning: ${data.stats.invalid.toLocaleString()} NaN/Inf pixels`
          : `Compared ${data.stats.total.toLocaleString()} pixels`;
        if (icSelected) icProbe(icSelected.x, icSelected.y);
      } else if (!icPending.size && !data.error) {
        $('ic-status').textContent = icMetadata.a && icMetadata.b ? 'Ready' : 'Waiting for both images…';
      }
    };

    $('ic-export').addEventListener('click', () => {
      if (!icReady) return;
      $('ic-canvas-diff').toBlob(blob => {
        if (!blob) return;
        const a = document.createElement('a');
        a.href = URL.createObjectURL(blob);
        a.download = `diff-${variantA || 'A'}-vs-${variantB || 'B'}-frame-${currentFrameIdx}.png`;
        a.click();
        setTimeout(() => URL.revokeObjectURL(a.href), 5000);
      }, 'image/png');
    });

    function prepareSlotLoad(slot, label) {
      const ticket = ++icTickets[slot];
      icPending.add(slot);
      worker.postMessage({ type: 'clear', slot });
      icClearDiff(); icResetProbe(); icSetMessage(null);
      $(`ic-name-${slot}`).textContent = label;
      $(`ic-name-${slot}`).title = label;
      $(`ic-meta-${slot}`).textContent = 'Loading…';
      $(`ic-canvas-${slot}`).hidden = true;
      $(`ic-empty-${slot}`).hidden = false;
      return ticket;
    }

    function sendPackedBufferToWorker(slot, ticket, packedBuffer, sceneGain = 1.0, colorMeta = null) {
      const headerSize = new DataView(packedBuffer).getUint32(0, true);
      const meta = JSON.parse(new TextDecoder().decode(new Uint8Array(packedBuffer, 4, headerSize)));
      meta.version = ticket;
      meta.sceneGain = sceneGain;
      if (colorMeta && typeof colorMeta === 'object') {
        if (colorMeta.colorSpace) meta.colorSpace = colorMeta.colorSpace;
        if (colorMeta.sample) meta.sample = colorMeta.sample;
        if (colorMeta.reinhardExposure) meta.reinhardExposure = colorMeta.reinhardExposure;
      }
      const buffer = packedBuffer.slice(4 + headerSize);
      icMetadata[slot] = meta;
      worker.postMessage({ type: 'load', slot, meta, buffer, revision: ++icRevision, config: icConfig }, [buffer]);
    }

    async function icDecodeViaServer(slot, ticket, rawBuffer, sceneGain = 1.0, colorMeta = null) {
      const resp = await fetch('/api/decode', {
        method: 'POST',
        headers: { 'Content-Type': 'application/octet-stream' },
        body: rawBuffer,
      });
      if (!resp.ok) {
        let errText = `HTTP ${resp.status}`;
        try {
          const errJson = await resp.json();
          if (errJson && errJson.error) errText = errJson.error;
        } catch (_) {}
        throw new Error(errText);
      }
      const packed = await resp.arrayBuffer();
      if (ticket !== icTickets[slot]) return;
      sendPackedBufferToWorker(slot, ticket, packed, sceneGain, colorMeta);
    }

    async function icLoadFromUrl(slot, label, url, sceneGain = 1.0, isPackedApi = false, colorMeta = null) {
      const ticket = prepareSlotLoad(slot, label);
      try {
        const resp = await fetch(url);
        if (!resp.ok) throw new Error(`HTTP ${resp.status} loading ${url}`);
        const body = await resp.arrayBuffer();
        if (ticket !== icTickets[slot]) return;
        localMediaAvailable = true;
        refreshMediaAvailabilityUI();

        if (isPackedApi) {
          sendPackedBufferToWorker(slot, ticket, body, sceneGain, colorMeta);
          return;
        }

        if (serverAvailable) {
          await icDecodeViaServer(slot, ticket, body, sceneGain, colorMeta);
          return;
        }

        // Check if raw bytes start with OpenEXR magic 0x76 0x2f 0x31 0x01
        if (body.byteLength >= 4 && new DataView(body).getUint32(0, true) === 0x01312f76) {
          worker.postMessage(
            {
              type: 'load_exr_bytes', slot, version: ticket, sceneGain,
              colorSpace: colorMeta && colorMeta.colorSpace,
              sample: colorMeta && colorMeta.sample,
              reinhardExposure: colorMeta && colorMeta.reinhardExposure,
              buffer: body, revision: ++icRevision, config: icConfig
            },
            [body]
          );
          return;
        }

        // Standard 8-bit image (PNG/JPEG/BMP/WebP)
        const blob = new Blob([body]);
        await icDecodeStandardImageBlob(slot, ticket, blob, label);
      } catch (err) {
        if (ticket === icTickets[slot]) {
          icPending.delete(slot);
          const fallbackVid = slot === 'a' ? $('video-a') : $('video-b');
          if (fallbackVid && fallbackVid.readyState >= 2 && fallbackVid.videoWidth > 0) {
            icExtractFromVideoElement(slot, ticket, fallbackVid, label);
          } else {
            $(`ic-meta-${slot}`).textContent = 'Cannot load over file:// (start python3 -m http.server)';
            icSetMessage(`To compare EXR frames directly, open this directory via python3 -m http.server or generate_html_report.py --serve.`);
          }
        }
      }
    }

    function icDecodeStandardImageBlob(slot, ticket, blob, label) {
      return new Promise((resolve, reject) => {
        const img = new Image();
        img.onload = () => {
          URL.revokeObjectURL(img.src);
          if (ticket !== icTickets[slot]) { resolve(); return; }
          try {
            const w = img.naturalWidth, h = img.naturalHeight;
            if (w < 1 || h < 1 || w > Math.floor(__MAX_IMAGE_PIXELS__ / h)) {
              throw new Error('Image dimensions out of bounds.');
            }
            const off = document.createElement('canvas');
            off.width = w; off.height = h;
            const ctx = off.getContext('2d');
            ctx.drawImage(img, 0, 0);
            const rgba = ctx.getImageData(0, 0, w, h).data;
            const totalPixels = w * h;
            const floatRgb = new Float32Array(totalPixels * 3);
            for (let p = 0, i = 0, j = 0; p < totalPixels; p++, i += 4, j += 3) {
              floatRgb[j] = rgba[i] / 255;
              floatRgb[j + 1] = rgba[i + 1] / 255;
              floatRgb[j + 2] = rgba[i + 2] / 255;
            }
            const meta = { width: w, height: h, format: '8-bit Image', linear: false, origin: [0, 0], version: ticket, sceneGain: 1.0 };
            icMetadata[slot] = meta;
            worker.postMessage({ type: 'load', slot, meta, buffer: floatRgb.buffer, revision: ++icRevision, config: icConfig }, [floatRgb.buffer]);
            resolve();
          } catch (err) {
            reject(err);
          }
        };
        img.onerror = () => {
          URL.revokeObjectURL(img.src);
          reject(new Error(`Cannot decode image ${label}`));
        };
        img.src = URL.createObjectURL(blob);
      });
    }

    function icExtractFromVideoElement(slot, ticket, vidEl, label) {
      try {
        const off = document.createElement('canvas');
        off.width = vidEl.videoWidth; off.height = vidEl.videoHeight;
        const ctx = off.getContext('2d');
        ctx.drawImage(vidEl, 0, 0);
        const rgba = ctx.getImageData(0, 0, off.width, off.height).data;
        const floatRgb = new Float32Array(off.width * off.height * 3);
        for (let p = 0, i = 0, j = 0; p < off.width * off.height; p++, i += 4, j += 3) {
          floatRgb[j] = rgba[i] / 255;
          floatRgb[j + 1] = rgba[i + 1] / 255;
          floatRgb[j + 2] = rgba[i + 2] / 255;
        }
        const meta = { width: off.width, height: off.height, format: 'MP4 Video Frame', linear: false, origin: [0, 0], version: ticket, sceneGain: 1.0 };
        icMetadata[slot] = meta;
        worker.postMessage({ type: 'load', slot, meta, buffer: floatRgb.buffer, revision: ++icRevision, config: icConfig }, [floatRgb.buffer]);
      } catch (err) {
        $(`ic-meta-${slot}`).textContent = 'Cannot read pixels over file://';
        icSetMessage('To compare EXR frames directly, open this directory via python3 -m http.server or generate_html_report.py --serve.');
      }
    }

    async function icLoadLocalFileObject(slot, file) {
      if (!file) return;
      const ticket = prepareSlotLoad(slot, file.name);
      try {
        const buf = await file.arrayBuffer();
        if (ticket !== icTickets[slot]) return;
        if (serverAvailable) {
          await icDecodeViaServer(slot, ticket, buf, 1.0);
          return;
        }
        if (buf.byteLength >= 4 && new DataView(buf).getUint32(0, true) === 0x01312f76) {
          worker.postMessage(
            { type: 'load_exr_bytes', slot, version: ticket, sceneGain: 1.0, buffer: buf, revision: ++icRevision, config: icConfig },
            [buf]
          );
        } else {
          await icDecodeStandardImageBlob(slot, ticket, new Blob([buf]), file.name);
        }
      } catch (err) {
        if (ticket === icTickets[slot]) {
          icPending.delete(slot);
          icSetMessage(`${file.name}: ${err.message}`);
        }
      }
    }

    // Host Server & Workspace Image Picker Modal
    let activePickerSlot = 'a';
    let currentBrowseDir = './';

    function getCompareCandidates(rep) {
      if (!rep) return [];
      return [...(rep.variants || []), ...(rep.reference_variants || [])];
    }

    function candidateDisplayName(vObj) {
      if (!vObj) return '—';
      return vObj.display_label || vObj.variant_id || '—';
    }

    function populatePickerVariants() {
      const candidates = getCompareCandidates(activeReport);
      $('picker-variant-select').innerHTML = candidates.map(v => `<option value="${esc(v.variant_id)}">${esc(candidateDisplayName(v))}</option>`).join('');
      updatePickerFrames();
    }
    function updatePickerFrames() {
      const vid = $('picker-variant-select').value;
      const vObj = getCompareCandidates(activeReport).find(v => v.variant_id === vid);
      const frames = (vObj && vObj.frames && vObj.frames.length) ? vObj.frames : (activeReport.frames || []);
      $('picker-frame-select').innerHTML = frames.map((f, i) => `<option value="${esc(f)}" ${i === currentFrameIdx ? 'selected' : ''}>#${i} · ${esc(f)}</option>`).join('');
    }
    $('picker-variant-select').addEventListener('change', updatePickerFrames);

    function appendWorkspaceRootShortcuts(items) {
      (activeReport.top_dirs || ['results/', 'videos/', 'reports/']).forEach(d => {
        items.push({ name: `📁 ${d}`, url: d, isDir: true });
      });
      (activeReport.variants || []).forEach(v => {
        if (v.relative_exr_dir) {
          items.push({ name: `📂 ${v.variant_id} EXR Output (${v.relative_exr_dir}/)`, url: `${v.relative_exr_dir}/`, isDir: true });
        }
      });
    }

    async function browseHostDirectory(dirUrl) {
      currentBrowseDir = dirUrl;
      $('picker-cwd-label').textContent = dirUrl;
      const listEl = $('picker-dir-list');
      listEl.innerHTML = '<div style="padding:10px 12px;color:var(--muted);">Loading directory…</div>';

      const items = [];
      if (dirUrl !== './' && dirUrl !== '') {
        const parts = dirUrl.replace(/\/+$/, '').split('/');
        parts.pop();
        const parentUrl = parts.length ? parts.join('/') + '/' : './';
        items.push({ name: '📁 .. (Parent Directory)', url: parentUrl, isDir: true });
      }

      try {
        const resp = await fetch(dirUrl);
        const text = await resp.text();
        const isReportHtml = text.includes('id="workspace-report-data"');
        if (!isReportHtml && (text.includes('<title>Directory listing for') || text.includes('<ul>'))) {
          const doc = new DOMParser().parseFromString(text, 'text/html');
          doc.querySelectorAll('a[href]').forEach(a => {
            const href = a.getAttribute('href') || '';
            if (!href || href.startsWith('?') || href.startsWith('#') || href.startsWith('http') || href === '../') return;
            const decodedName = decodeURIComponent(href);
            const isDir = href.endsWith('/');
            const lower = decodedName.toLowerCase();
            const isImg = ['.exr', '.png', '.jpg', '.jpeg', '.bmp', '.webp'].some(ext => lower.endsWith(ext));
            if (isDir || isImg) {
              const targetUrl = (dirUrl === './' ? '' : dirUrl) + href;
              items.push({ name: `${isDir ? '📁 ' : '🖼️ '}${decodedName}`, url: targetUrl, isDir, rawName: decodedName });
            }
          });
        } else if (dirUrl === './') {
          appendWorkspaceRootShortcuts(items);
        }
      } catch (_) {
        if (dirUrl === './') {
          appendWorkspaceRootShortcuts(items);
        }
      }

      if (!items.length) {
        listEl.innerHTML = '<div style="padding:10px 12px;color:var(--muted);">No subdirectories or supported images found.</div>';
        return;
      }
      listEl.innerHTML = '';
      items.forEach(item => {
        const row = document.createElement('div');
        row.className = 'file-browser-item';
        row.innerHTML = `<span>${esc(item.name)}</span><span style="color:var(--muted);font-size:11.5px;">${item.isDir ? 'Open Folder' : 'Select Image'}</span>`;
        row.addEventListener('click', () => {
          if (item.isDir) {
            browseHostDirectory(item.url);
          } else {
            $('img-picker-modal').hidden = true;
            icLoadFromUrl(activePickerSlot, item.url, item.url, activeReport.dataset_exposure || 1.0, false);
          }
        });
        listEl.appendChild(row);
      });
    }

    function openImagePickerModal(slot) {
      activePickerSlot = slot;
      $('img-picker-title').textContent = `Select Image for Slot ${slot.toUpperCase()} (${slot === 'a' ? 'Reference' : 'Candidate'})`;
      populatePickerVariants();
      $('picker-variant-select').value = (slot === 'a' ? variantA : variantB) || '';
      updatePickerFrames();
      browseHostDirectory(currentBrowseDir || './');
      $('img-picker-modal').hidden = false;
    }

    $('btn-open-img-a').addEventListener('click', () => openImagePickerModal('a'));
    $('btn-open-img-b').addEventListener('click', () => openImagePickerModal('b'));
    $('img-picker-close').addEventListener('click', () => { $('img-picker-modal').hidden = true; });
    $('img-picker-modal').addEventListener('click', e => {
      if (e.target === $('img-picker-modal')) $('img-picker-modal').hidden = true;
    });

    $('btn-picker-load-variant').addEventListener('click', () => {
      const vid = $('picker-variant-select').value;
      const fname = $('picker-frame-select').value;
      const vObj = getCompareCandidates(activeReport).find(v => v.variant_id === vid);
      if (!vObj || !fname) return;
      $('img-picker-modal').hidden = true;
      loadVariantFrameForSlot(activePickerSlot, vObj, fname);
    });

    $('btn-picker-load-url').addEventListener('click', () => {
      const url = $('picker-custom-url').value.trim();
      if (!url) return;
      $('img-picker-modal').hidden = true;
      icLoadFromUrl(activePickerSlot, url, url, activeReport.dataset_exposure || 1.0, false);
    });

    $('btn-picker-local-file').addEventListener('click', () => {
      $('img-picker-modal').hidden = true;
      $(`ic-file-${activePickerSlot}`).click();
    });

    ['a', 'b'].forEach(slot => {
      $(`ic-file-${slot}`).addEventListener('change', e => {
        icLoadLocalFileObject(slot, e.target.files[0]);
        e.target.value = '';
      });
      const panel = document.querySelector(`.ic-panel[data-slot="${slot}"]`);
      panel.addEventListener('dragover', e => { e.preventDefault(); panel.classList.add('dragover'); });
      panel.addEventListener('dragleave', e => { if (!panel.contains(e.relatedTarget)) panel.classList.remove('dragover'); });
      panel.addEventListener('drop', e => {
        e.preventDefault(); panel.classList.remove('dragover');
        icLoadLocalFileObject(slot, e.dataTransfer.files[0]);
      });
    });

    // Unified HiDPI Single-Canvas Wipe & Side-by-Side Video Renderer
    // Renders both Video A and Video B through the exact same Canvas2D pipeline so browsers (e.g. Firefox/Zen
    // DirectComposition hardware video overlays) never sharpen or color-convert one side differently from the other.
    function createDualVideoCanvasController({
      wipeViewportEl,
      wipeCanvasEl,
      sbsViewportEl,
      sbsCanvasAEl,
      sbsCanvasBEl,
      videoAEl,
      videoBEl,
      getState,
    }) {
      const wipeCtx = wipeCanvasEl ? wipeCanvasEl.getContext('2d') : null;
      const sbsCtxA = sbsCanvasAEl ? sbsCanvasAEl.getContext('2d') : null;
      const sbsCtxB = sbsCanvasBEl ? sbsCanvasBEl.getContext('2d') : null;
      let rafId = 0;
      let loopId = 0;

      const syncSbsAspect = () => {
        [
          [videoAEl, sbsCanvasAEl],
          [videoBEl, sbsCanvasBEl],
        ].forEach(([vid, cnv]) => {
          if (vid && cnv && vid.videoWidth > 0 && vid.videoHeight > 0) {
            const nextAspect = `${vid.videoWidth} / ${vid.videoHeight}`;
            if (cnv.style.aspectRatio !== nextAspect) {
              cnv.style.aspectRatio = nextAspect;
            }
          }
        });
      };

      const srgbToLinLut = new Float32Array(256);
      const invReinhardLut = new Uint8Array(256);
      const linToSrgbByte = (x) => {
        const clamped = Math.min(1.0, Math.max(0.0, x));
        const outSrgb = clamped <= 0.0031308 ? (12.92 * clamped) : (1.055 * (clamped ** (1.0 / 2.4)) - 0.055);
        return Math.round(Math.min(1.0, Math.max(0.0, outSrgb)) * 255.0);
      };
      for (let i = 0; i < 256; i++) {
        const s = i / 255.0;
        const lin = s <= 0.04045 ? (s / 12.92) : (((s + 0.055) / 1.055) ** 2.4);
        srgbToLinLut[i] = lin;
        invReinhardLut[i] = linToSrgbByte(lin / Math.max(1.0 - lin, 0.04));
      }

      const applyLinearLutToCanvas = (ctx, cw, ch, sampleKind) => {
        try {
          const imgData = ctx.getImageData(0, 0, cw, ch);
          const data = imgData.data;
          if (sampleKind === 'nss') {
            // Exact inverse Karis: rgb_lin = rgb_tm / max(1 - luma_tm, 0.04)
            for (let i = 0; i < data.length; i += 4) {
              const r = srgbToLinLut[data[i]];
              const g = srgbToLinLut[data[i + 1]];
              const b = srgbToLinLut[data[i + 2]];
              const luma = 0.2126 * r + 0.7152 * g + 0.0722 * b;
              const inv = 1.0 / Math.max(1.0 - luma, 0.04);
              data[i] = linToSrgbByte(r * inv);
              data[i + 1] = linToSrgbByte(g * inv);
              data[i + 2] = linToSrgbByte(b * inv);
            }
          } else {
            // Exact inverse Reinhard (NFRU HDR): c_lin = c_tm / max(1 - c_tm, 0.04)
            for (let i = 0; i < data.length; i += 4) {
              data[i] = invReinhardLut[data[i]];
              data[i + 1] = invReinhardLut[data[i + 1]];
              data[i + 2] = invReinhardLut[data[i + 2]];
            }
          }
          ctx.putImageData(imgData, 0, 0);
        } catch (_) {}
      };

      const drawSbsPanel = (ctx, cnv, vid, useLinearLut, sampleKind) => {
        if (!ctx || !cnv) return;
        const dpr = window.devicePixelRatio || 1;
        const wCss = cnv.clientWidth;
        const hCss = cnv.clientHeight;
        if (wCss <= 0 || hCss <= 0) return;
        const cw = Math.max(1, Math.round(wCss * dpr));
        const ch = Math.max(1, Math.round(hCss * dpr));
        if (cnv.width !== cw || cnv.height !== ch) {
          cnv.width = cw;
          cnv.height = ch;
        }
        ctx.fillStyle = '#0f172a';
        ctx.fillRect(0, 0, cw, ch);
        if (!vid || vid.readyState < 2 || vid.videoWidth <= 0 || vid.videoHeight <= 0) return;
        const scale = Math.min(cw / vid.videoWidth, ch / vid.videoHeight);
        const dw = vid.videoWidth * scale;
        const dh = vid.videoHeight * scale;
        const dx = (cw - dw) * 0.5;
        const dy = (ch - dh) * 0.5;
        ctx.imageSmoothingEnabled = true;
        ctx.imageSmoothingQuality = 'high';
        ctx.drawImage(vid, dx, dy, dw, dh);
        if (useLinearLut) applyLinearLutToCanvas(ctx, cw, ch, sampleKind);
      };

      const drawNow = () => {
        const state = getState();
        const useLinearLut = state.colorSpace === 'linear' && state.supportsLinearToggle !== false;
        const sampleKind = state.sample || 'nfru';
        if (sbsViewportEl && !sbsViewportEl.hidden) {
          syncSbsAspect();
          drawSbsPanel(sbsCtxA, sbsCanvasAEl, videoAEl, useLinearLut, sampleKind);
          drawSbsPanel(sbsCtxB, sbsCanvasBEl, videoBEl, useLinearLut, sampleKind);
          return;
        }
        if (!wipeCtx || !wipeCanvasEl || !wipeViewportEl || wipeViewportEl.hidden) return;
        const dpr = window.devicePixelRatio || 1;
        const wCss = wipeViewportEl.clientWidth;
        const hCss = wipeViewportEl.clientHeight;
        if (wCss <= 0 || hCss <= 0) return;
        const cw = Math.max(1, Math.round(wCss * dpr));
        const ch = Math.max(1, Math.round(hCss * dpr));
        if (wipeCanvasEl.width !== cw || wipeCanvasEl.height !== ch) {
          wipeCanvasEl.width = cw;
          wipeCanvasEl.height = ch;
        }
        wipeCtx.clearRect(0, 0, cw, ch);
        const splitPct = Math.max(0, Math.min(100, Number(state.splitPct)));
        const zoom = Number(state.zoom) || 1;
        const panX = Number(state.panX) || 0;
        const panY = Number(state.panY) || 0;
        const splitDevX = Math.round((splitPct / 100) * cw);

        const computeDest = (vw, vh) => {
          const baseScale = Math.min(wCss / vw, hCss / vh);
          const fitW = vw * baseScale;
          const fitH = vh * baseScale;
          const fitX = (wCss - fitW) * 0.5;
          const fitY = (hCss - fitH) * 0.5;
          return {
            dx: (panX + fitX * zoom) * dpr,
            dy: (panY + fitY * zoom) * dpr,
            dw: fitW * zoom * dpr,
            dh: fitH * zoom * dpr,
          };
        };

        wipeCtx.imageSmoothingEnabled = zoom < 2.5;
        wipeCtx.imageSmoothingQuality = 'high';

        if (splitDevX > 0 && videoAEl && videoAEl.readyState >= 2 && videoAEl.videoWidth > 0 && videoAEl.videoHeight > 0) {
          wipeCtx.save();
          wipeCtx.beginPath();
          wipeCtx.rect(0, 0, splitDevX, ch);
          wipeCtx.clip();
          const dA = computeDest(videoAEl.videoWidth, videoAEl.videoHeight);
          wipeCtx.drawImage(videoAEl, dA.dx, dA.dy, dA.dw, dA.dh);
          wipeCtx.restore();
        }
        if (splitDevX < cw && videoBEl && videoBEl.readyState >= 2 && videoBEl.videoWidth > 0 && videoBEl.videoHeight > 0) {
          wipeCtx.save();
          wipeCtx.beginPath();
          wipeCtx.rect(splitDevX, 0, cw - splitDevX, ch);
          wipeCtx.clip();
          const dB = computeDest(videoBEl.videoWidth, videoBEl.videoHeight);
          wipeCtx.drawImage(videoBEl, dB.dx, dB.dy, dB.dw, dB.dh);
          wipeCtx.restore();
        }
        if (useLinearLut) {
          applyLinearLutToCanvas(wipeCtx, cw, ch, sampleKind);
        }
      };

      const scheduleDraw = () => {
        drawNow();
        if (!rafId) {
          rafId = requestAnimationFrame(() => {
            rafId = 0;
            drawNow();
          });
        }
      };

      const tickLoop = () => {
        loopId = 0;
        drawNow();
        const playing = (videoAEl && !videoAEl.paused && !videoAEl.ended)
          || (videoBEl && !videoBEl.paused && !videoBEl.ended);
        if (playing) {
          loopId = requestAnimationFrame(tickLoop);
        }
      };

      const ensureLoop = () => {
        if (!loopId) {
          loopId = requestAnimationFrame(tickLoop);
        }
      };

      [videoAEl, videoBEl].filter(Boolean).forEach(v => {
        ['loadedmetadata', 'loadeddata', 'canplay', 'seeked', 'timeupdate', 'pause', 'ended'].forEach(ev => {
          v.addEventListener(ev, scheduleDraw);
        });
        v.addEventListener('play', ensureLoop);
      });

      if (typeof ResizeObserver !== 'undefined') {
        const ro = new ResizeObserver(scheduleDraw);
        [wipeViewportEl, sbsCanvasAEl, sbsCanvasBEl].filter(Boolean).forEach(el => ro.observe(el));
      }
      window.addEventListener('resize', scheduleDraw);

      return { drawNow, scheduleDraw, ensureLoop };
    }

    function waitVideoReady(el) {
      return new Promise(resolve => {
        if (!el || !el.getAttribute('src') || el.readyState >= 2) {
          resolve();
          return;
        }
        let settled = false;
        const done = () => {
          if (settled) return;
          settled = true;
          el.removeEventListener('loadeddata', done);
          el.removeEventListener('error', done);
          resolve();
        };
        el.addEventListener('loadeddata', done, { once: true });
        el.addEventListener('error', done, { once: true });
        setTimeout(done, 800);
      });
    }

    function waitVideoSeeked(el, targetTime, forceRepaint = false) {
      return new Promise(resolve => {
        if (!el || !el.getAttribute('src')) {
          resolve();
          return;
        }
        try {
          const seekTarget = (forceRepaint && targetTime === 0) ? 0.0001 : targetTime;
          if (!forceRepaint && Math.abs((el.currentTime || 0) - seekTarget) < 0.005 && !el.seeking) {
            resolve();
            return;
          }
          let settled = false;
          const done = () => {
            if (settled) return;
            settled = true;
            el.removeEventListener('seeked', done);
            el.removeEventListener('error', done);
            resolve();
          };
          el.addEventListener('seeked', done, { once: true });
          el.addEventListener('error', done, { once: true });
          setTimeout(done, 600);
          el.currentTime = seekTarget;
        } catch (_) {
          resolve();
        }
      });
    }

    const videoA = $('video-a'), videoB = $('video-b');
    let wipeSplitPct = 50;
    let wipeZoom = 1, wipePanX = 0, wipePanY = 0;
    let isVariantSyncPlaying = false;
    let variantSyncTicket = 0;
    function syncPlayButtonLabel() {
      $('btn-video-play').textContent = isVariantSyncPlaying ? '⏸ Pause' : '▶ Play Sync';
    }
    let compareSupportsLinearToggle = true;
    const mainWipeCtrl = createDualVideoCanvasController({
      wipeViewportEl: $('wipe-viewport'),
      wipeCanvasEl: $('wipe-canvas'),
      sbsViewportEl: $('sbs-viewport'),
      sbsCanvasAEl: $('sbs-canvas-a'),
      sbsCanvasBEl: $('sbs-canvas-b'),
      videoAEl: videoA,
      videoBEl: videoB,
      getState: () => ({
        splitPct: wipeSplitPct, zoom: wipeZoom, panX: wipePanX, panY: wipePanY,
        colorSpace: compareColorSpace,
        sample: (activeReport && activeReport.sample) || 'nfru',
        supportsLinearToggle: compareSupportsLinearToggle,
      }),
    });

    function setCompareColorSpace(mode, triggerIc = true) {
      compareColorSpace = (mode === 'linear') ? 'linear' : 'tonemapped';
      if ($('btn-cs-tonemapped')) $('btn-cs-tonemapped').classList.toggle('btn-primary', compareColorSpace === 'tonemapped');
      if ($('btn-cs-linear')) $('btn-cs-linear').classList.toggle('btn-primary', compareColorSpace === 'linear');
      if ($('ic-color-space') && $('ic-color-space').value !== compareColorSpace) {
        $('ic-color-space').value = compareColorSpace;
      }
      icConfig.colorSpace = compareColorSpace;
      mainWipeCtrl.scheduleDraw();
      if (triggerIc && !$('subview-pixel').hidden) {
        icUpdate();
      }
    }
    if ($('btn-cs-tonemapped')) $('btn-cs-tonemapped').addEventListener('click', () => setCompareColorSpace('tonemapped'));
    if ($('btn-cs-linear')) $('btn-cs-linear').addEventListener('click', () => setCompareColorSpace('linear'));

    function updateWipeSplit(pct, preserveBlinkLabel = false) {
      wipeSplitPct = Math.max(0, Math.min(100, Number(pct)));
      $('wipe-split-range').value = String(wipeSplitPct);
      $('wipe-split-label').textContent = `${wipeSplitPct.toFixed(0)}%`;
      $('wipe-divider').style.left = `${wipeSplitPct}%`;
      if (!preserveBlinkLabel && $('btn-blink-ab')) {
        $('btn-blink-ab').textContent = 'Blink A ↔ B';
      }
      mainWipeCtrl.scheduleDraw();
    }
    $('wipe-split-range').addEventListener('input', e => updateWipeSplit(e.target.value));
    if ($('btn-wipe-split-50')) {
      $('btn-wipe-split-50').addEventListener('click', () => updateWipeSplit(50));
    }

    let draggingWipeDivider = false;
    let draggingWipePan = false;
    let panStartX = 0, panStartY = 0;

    $('wipe-divider').addEventListener('pointerdown', e => {
      e.stopPropagation();
      draggingWipeDivider = true;
      $('wipe-divider').setPointerCapture(e.pointerId);
    });
    $('wipe-viewport').addEventListener('pointerdown', e => {
      if (e.target === $('wipe-divider') || $('wipe-divider').contains(e.target)) return;
      draggingWipePan = true;
      panStartX = e.clientX - wipePanX;
      panStartY = e.clientY - wipePanY;
      $('wipe-viewport').classList.add('panning');
      $('wipe-viewport').setPointerCapture(e.pointerId);
    });
    window.addEventListener('pointermove', e => {
      if (draggingWipeDivider) {
        const rect = $('wipe-viewport').getBoundingClientRect();
        if (rect.width > 0) updateWipeSplit(((e.clientX - rect.left) / rect.width) * 100);
      } else if (draggingWipePan) {
        wipePanX = e.clientX - panStartX;
        wipePanY = e.clientY - panStartY;
        applyWipeTransform();
      }
    });
    window.addEventListener('pointerup', () => {
      draggingWipeDivider = false;
      draggingWipePan = false;
      $('wipe-viewport').classList.remove('panning');
    });

    function applyWipeTransform() {
      $('wipe-zoom-label').textContent = `${Math.round(wipeZoom * 100)}%`;
      $('wipe-zoom-range').value = String(Math.round(wipeZoom * 100));
      mainWipeCtrl.scheduleDraw();
    }
    function setWipeZoomAroundPoint(nextZoom, cx, cy) {
      const clamped = Math.max(0.5, Math.min(8, nextZoom));
      wipePanX = cx - (cx - wipePanX) * (clamped / wipeZoom);
      wipePanY = cy - (cy - wipePanY) * (clamped / wipeZoom);
      wipeZoom = clamped;
      if (Math.abs(wipeZoom - 1) < 0.01) { wipeZoom = 1; wipePanX = 0; wipePanY = 0; }
      applyWipeTransform();
    }
    $('wipe-zoom-range').addEventListener('input', e => {
      const rect = $('wipe-viewport').getBoundingClientRect();
      setWipeZoomAroundPoint(Number(e.target.value) / 100, rect.width / 2, rect.height / 2);
    });
    $('btn-wipe-reset-zoom').addEventListener('click', () => {
      wipeZoom = 1; wipePanX = 0; wipePanY = 0;
      applyWipeTransform();
    });
    $('wipe-viewport').addEventListener('wheel', e => {
      if (!(e.ctrlKey || e.metaKey)) return;
      e.preventDefault();
      const rect = $('wipe-viewport').getBoundingClientRect();
      setWipeZoomAroundPoint(wipeZoom * Math.exp(-e.deltaY * 0.0018), e.clientX - rect.left, e.clientY - rect.top);
    }, { passive: false });

    // Blink A <-> B (click to toggle full A vs full B; also restores on slider/divider move)
    $('btn-blink-ab').addEventListener('click', () => {
      if (wipeSplitPct >= 99) {
        updateWipeSplit(0, true);
        $('btn-blink-ab').textContent = 'Blink: Showing B (Click → A)';
      } else {
        updateWipeSplit(100, true);
        $('btn-blink-ab').textContent = 'Blink: Showing A (Click → B)';
      }
    });

    $('select-wipe-layout').addEventListener('change', () => {
      const isWipe = $('select-wipe-layout').value === 'wipe';
      $('wipe-viewport').hidden = !isWipe;
      $('wipe-slider-ctl').hidden = !isWipe;
      if ($('btn-blink-ab')) $('btn-blink-ab').hidden = !isWipe;
      $('sbs-viewport').hidden = isWipe;
      mainWipeCtrl.scheduleDraw();
    });

    function allVideos() { return [videoA, videoB]; }
    $('btn-video-play').addEventListener('click', async () => {
      const rate = Number($('select-video-speed').value) || 1;
      const actuallyPlaying = isVariantSyncPlaying && Boolean((videoA && !videoA.paused) || (videoB && !videoB.paused));
      if (!actuallyPlaying) {
        isVariantSyncPlaying = true;
        syncPlayButtonLabel();
        const fps = activeReport.fps || 30;
        const fallbackTime = (currentFrameIdx + 0.15) / fps;
        const refTime = (videoA && Number.isFinite(videoA.currentTime) && videoA.currentTime > 0) ? videoA.currentTime : fallbackTime;
        await Promise.all(allVideos().map(v => {
          v.playbackRate = rate;
          return waitVideoSeeked(v, refTime, true);
        }));
        if (!isVariantSyncPlaying) return;
        const activeVids = allVideos().filter(v => v.getAttribute('src'));
        const results = await Promise.all(activeVids.map(v => v.play().then(() => true).catch(() => false)));
        if (activeVids.length === 0 || results.every(ok => !ok)) {
          isVariantSyncPlaying = false;
        } else {
          mainWipeCtrl.ensureLoop();
        }
        syncPlayButtonLabel();
      } else {
        isVariantSyncPlaying = false;
        syncPlayButtonLabel();
        allVideos().forEach(v => v.pause());
        const refTime = (videoA && Number.isFinite(videoA.currentTime)) ? videoA.currentTime : ((currentFrameIdx + 0.15) / (activeReport.fps || 30));
        await waitVideoSeeked(videoB, refTime, true);
        mainWipeCtrl.scheduleDraw();
      }
    });
    $('select-video-speed').addEventListener('change', () => {
      const rate = Number($('select-video-speed').value) || 1;
      allVideos().forEach(v => { v.playbackRate = rate; });
    });

    videoA.addEventListener('timeupdate', () => {
      if (!videoA.paused) {
        const fps = activeReport.fps || 30;
        const idx = Math.min(Math.max(0, Math.round(videoA.currentTime * fps)), Math.max(0, (activeReport.frames || []).length - 1));
        currentFrameIdx = idx;
        $('frame-number-input').value = String(idx);
        $('frame-slider').value = String(idx);
        $('frame-filename-badge').textContent = (activeReport.frames || [])[idx] || `#${idx}`;
        if (Math.abs(videoB.currentTime - videoA.currentTime) > 0.04) videoB.currentTime = videoA.currentTime;
      }
    });

    function resolveVariantFrameGain(vObj, frameName) {
      if (!vObj) return 1.0;
      const fe = vObj.frame_exposures || (vObj.video && vObj.video.frame_exposures) || null;
      if (fe && frameName && Number.isFinite(fe[frameName]) && fe[frameName] > 0) {
        return fe[frameName];
      }
      return vObj.display_gain || 1.0;
    }

    function loadVariantFrameForSlot(slot, vObj, frameName) {
      if (!vObj || !frameName) return;
      const resolvedFrame = (vObj.frame_mapping && vObj.frame_mapping[frameName]) || frameName;
      const labelSuffix = resolvedFrame !== frameName ? `${frameName} → ${resolvedFrame}` : frameName;
      const label = `${candidateDisplayName(vObj)} · ${labelSuffix}`;
      const gain = resolveVariantFrameGain(vObj, resolvedFrame);
      const colorMeta = {
        colorSpace: vObj.color_space || null,
        sample: activeReport.sample || 'nss',
        reinhardExposure: vObj.reinhard_exposure || activeReport.dataset_exposure || 1.0,
      };
      if (serverAvailable && serverVariants.has(vObj.variant_id)) {
        const wsParam = activeReport.workspace_name ? `workspace=${encodeURIComponent(activeReport.workspace_name)}&` : '';
        icLoadFromUrl(
          slot,
          label,
          `/api/frame?${wsParam}variant=${encodeURIComponent(vObj.variant_id)}&frame=${encodeURIComponent(resolvedFrame)}`,
          gain,
          true,
          colorMeta
        );
      } else if (vObj.relative_exr_dir) {
        icLoadFromUrl(
          slot,
          label,
          `${vObj.relative_exr_dir}/${encodeURIComponent(resolvedFrame)}`,
          gain,
          false,
          colorMeta
        );
      }
    }

    function loadSelectedVariantFrameToIC() {
      const frames = activeReport.frames || [];
      const frameName = frames[currentFrameIdx];
      if (!frameName) return;
      const candidates = getCompareCandidates(activeReport);
      const vA = candidates.find(v => v.variant_id === variantA);
      const vB = candidates.find(v => v.variant_id === variantB);
      if (vA) loadVariantFrameForSlot('a', vA, frameName);
      if (vB) loadVariantFrameForSlot('b', vB, frameName);
    }

    function switchCompareTab(mode) {
      ['wipe', 'pixel', 'grid'].forEach(m => {
        const btn = $(`tab-btn-${m}`);
        const sub = $(`subview-${m}`);
        if (btn) btn.classList.toggle('active', m === mode);
        if (sub) sub.hidden = m !== mode;
      });
      if (mode === 'pixel') {
        requestAnimationFrame(() => {
          icResizeViews();
          loadSelectedVariantFrameToIC();
        });
      }
    }
    ['wipe', 'pixel', 'grid'].forEach(m => {
      const btn = $(`tab-btn-${m}`);
      if (btn) btn.addEventListener('click', () => switchCompareTab(m));
    });
    $('btn-inspect-frame-in-ic').addEventListener('click', () => {
      isVariantSyncPlaying = false;
      syncPlayButtonLabel();
      allVideos().forEach(v => v.pause());
      switchCompareTab('pixel');
    });
    $('btn-force-open-ic').addEventListener('click', () => {
      $('shared-single-file-banner').hidden = true;
      $('compare-interactive-body').hidden = false;
      switchCompareTab('pixel');
    });

    async function setFrameIndex(idx) {
      const frames = activeReport.frames || [];
      const maxIdx = Math.max(0, frames.length - 1);
      currentFrameIdx = Math.max(0, Math.min(maxIdx, Number(idx) || 0));
      $('frame-number-input').value = String(currentFrameIdx);
      $('frame-slider').value = String(currentFrameIdx);
      $('frame-filename-badge').textContent = frames[currentFrameIdx] || `Frame ${currentFrameIdx}`;

      const fps = activeReport.fps || 30;
      const targetTime = (currentFrameIdx + 0.15) / fps;
      isVariantSyncPlaying = false;
      syncPlayButtonLabel();
      allVideos().forEach(v => v.pause());
      if (!$('subview-pixel').hidden) {
        loadSelectedVariantFrameToIC();
      }
      await Promise.all(allVideos().map(v => waitVideoSeeked(v, targetTime, true)));
      mainWipeCtrl.scheduleDraw();
    }

    $('frame-number-input').addEventListener('change', e => setFrameIndex(e.target.value));
    $('frame-slider').addEventListener('input', e => setFrameIndex(e.target.value));
    $('btn-frame-first').addEventListener('click', () => setFrameIndex(0));
    $('btn-frame-prev').addEventListener('click', () => setFrameIndex(currentFrameIdx - 1));
    $('btn-frame-next').addEventListener('click', () => setFrameIndex(currentFrameIdx + 1));
    $('btn-frame-last').addEventListener('click', () => setFrameIndex((activeReport.frames || []).length - 1));

    window.addEventListener('keydown', e => {
      if (['INPUT', 'SELECT', 'TEXTAREA'].includes((e.target || {}).tagName)) return;
      if (e.key === 'ArrowLeft') { e.preventDefault(); setFrameIndex(currentFrameIdx - 1); }
      else if (e.key === 'ArrowRight') { e.preventDefault(); setFrameIndex(currentFrameIdx + 1); }
    });

    function formatParamVal(val) {
      if (val === undefined || val === null) return 'null';
      if (typeof val === 'number') return String(Number(val.toPrecision(6)));
      return JSON.stringify(val);
    }

    function renderVariantSlotVideoMeta(vObj, vidEl) {
      if (!vObj) return '';
      const vidMeta = vObj.video || {};
      const pvDims = (vObj.post_validation && vObj.post_validation.dimensions) || {};
      const w = vidMeta.width || pvDims.width || (vidEl && vidEl.videoWidth) || null;
      const h = vidMeta.height || pvDims.height || (vidEl && vidEl.videoHeight) || null;
      const fCount = vidMeta.frame_count ?? vObj.saved_frame_count ?? (Array.isArray(vObj.frames) ? vObj.frames.length : null);
      const fpsVal = vidMeta.fps || activeReport.fps || 30;
      const safeMp4 = safeRelMp4Src(vObj.relative_video_path);
      const parts = [];
      if (w && h) parts.push(`<code>${esc(w)}×${esc(h)}</code>`);
      if (fCount != null) parts.push(`<code>${esc(fCount)}</code> frames @ <code>${esc(fpsVal)}</code> fps`);
      if (safeMp4) parts.push(`<a href="${esc(safeMp4)}" target="_blank" rel="noopener noreferrer">Open MP4</a>`);
      if (!parts.length) return '';
      return `<span class="slot-video-meta">${parts.join(' · ')}</span>`;
    }

    async function updateVariantPairSelection() {
      const ticket = ++variantSyncTicket;
      const candidates = getCompareCandidates(activeReport);
      const vA = candidates.find(v => v.variant_id === variantA);
      const vB = candidates.find(v => v.variant_id === variantB);
      $('select-variant-a').value = variantA || '';
      $('select-variant-b').value = variantB || '';

      document.querySelectorAll('#variants-tbody tr').forEach(tr => {
        tr.classList.toggle('selected-a', tr.dataset.vid === variantA);
        tr.classList.toggle('selected-b', tr.dataset.vid === variantB);
      });

      const paramMeta = [
        ['jitter_scale', 'JitterScale'],
        ['motion_vector_scale', 'MotionVectorScale'],
        ['reverse_z', 'ReverseZ'],
        ['flip_depth', 'FlipDepth'],
        ['motion_vectors_jitter_cancellation', 'MVJitterCancel'],
        ['transpose_view_projection', 'TransposeVP'],
        ['exposure', 'Exposure'],
        ['tonemap', 'Tonemap']
      ];

      const slotParamsAEl = $('slot-params-a');
      const slotParamsBEl = $('slot-params-b');
      slotParamsAEl.innerHTML = '';
      slotParamsBEl.innerHTML = '';

      if (vA && vB) {
        if (vA.is_reference || vB.is_reference) {
          [[vA, slotParamsAEl, 'chip-a'], [vB, slotParamsBEl, 'chip-b']].forEach(([vObj, el, cls]) => {
            if (vObj.is_reference) {
              const note = vObj.alignment_note ? ` · ${vObj.alignment_note}` : '';
              el.innerHTML = `<span class="slot-param-chip ${cls}"><span>REF</span> <strong>${esc(vObj.color_space || 'matched')}</strong>${esc(note)}</span>`;
            } else {
              el.innerHTML = `<span class="slot-param-chip ${cls}"><span>Replay</span> <strong>${esc(vObj.color_space || 'matched')}</strong></span>`;
            }
          });
        } else {
          const pA = vA.parameters || {}, pB = vB.parameters || {};
          let diffCount = 0;
          paramMeta.forEach(([k, label]) => {
            const strA = formatParamVal(pA[k]);
            const strB = formatParamVal(pB[k]);
            if (strA !== strB) {
              diffCount++;

              const chipA = document.createElement('span');
              chipA.className = 'slot-param-chip chip-a';
              chipA.innerHTML = `<span>★ ${esc(label)}:</span> <strong>${esc(strA)}</strong>`;
              slotParamsAEl.appendChild(chipA);

              const chipB = document.createElement('span');
              chipB.className = 'slot-param-chip chip-b';
              chipB.innerHTML = `<span>★ ${esc(label)}:</span> <strong>${esc(strB)}</strong>`;
              slotParamsBEl.appendChild(chipB);
            }
          });
          if (diffCount === 0) {
            slotParamsAEl.innerHTML = '<span style="font-size:12px;color:var(--muted);">Same parameters as B</span>';
            slotParamsBEl.innerHTML = '<span style="font-size:12px;color:var(--muted);">Same parameters as A</span>';
          }
        }
      }

      const metaHtmlA = renderVariantSlotVideoMeta(vA, videoA);
      if (metaHtmlA) slotParamsAEl.insertAdjacentHTML('beforeend', metaHtmlA);
      const metaHtmlB = renderVariantSlotVideoMeta(vB, videoB);
      if (metaHtmlB) slotParamsBEl.insertAdjacentHTML('beforeend', metaHtmlB);

      const nameA = candidateDisplayName(vA);
      const nameB = candidateDisplayName(vB);
      if ($('wipe-label-a')) $('wipe-label-a').textContent = `A · ${nameA}`;
      if ($('wipe-label-b')) $('wipe-label-b').textContent = `B · ${nameB}`;
      $('sbs-label-a').textContent = `A: ${nameA}`;
      $('sbs-label-b').textContent = `B: ${nameB}`;

      const shouldPlay = isVariantSyncPlaying || Boolean((videoA && !videoA.paused) || (videoB && !videoB.paused));
      isVariantSyncPlaying = shouldPlay;
      syncPlayButtonLabel();

      const fps = activeReport.fps || 30;
      const activeTime = (!videoA.paused && Number.isFinite(videoA.currentTime))
        ? videoA.currentTime
        : ((!videoB.paused && Number.isFinite(videoB.currentTime)) ? videoB.currentTime : ((currentFrameIdx + 0.15) / fps));
      const targetTime = activeTime < 0.002 ? 0 : activeTime;
      const rate = Number($('select-video-speed').value) || 1;

      allVideos().forEach(el => el.pause());

      [[videoA, vA], [videoB, vB]].forEach(([el, vObj]) => {
        const src = (vObj && safeRelMp4Src(vObj.relative_video_path)) || '';
        if (src) {
          if (el.getAttribute('src') !== src) {
            el.setAttribute('src', src);
            el.load();
          }
          el.onloadedmetadata = () => {
            localMediaAvailable = true;
            refreshMediaAvailabilityUI();
            mainWipeCtrl.scheduleDraw();
          };
          el.onerror = () => { refreshMediaAvailabilityUI(); };
        } else {
          el.removeAttribute('src');
          mainWipeCtrl.scheduleDraw();
        }
      });

      if (!$('subview-pixel').hidden) {
        loadSelectedVariantFrameToIC();
      }

      await Promise.all(allVideos().map(waitVideoReady));
      if (ticket !== variantSyncTicket) return;
      if (videoA.readyState >= 1 || videoB.readyState >= 1) {
        localMediaAvailable = true;
        refreshMediaAvailabilityUI();
      }
      await Promise.all(allVideos().map(el => {
        el.playbackRate = rate;
        return waitVideoSeeked(el, targetTime, true);
      }));
      if (ticket !== variantSyncTicket) return;
      mainWipeCtrl.scheduleDraw();

      if (isVariantSyncPlaying) {
        const activeVids = allVideos().filter(v => v.getAttribute('src'));
        const results = await Promise.all(activeVids.map(el => el.play().then(() => true).catch(() => false)));
        if (ticket !== variantSyncTicket) return;
        if (activeVids.length === 0 || results.every(ok => !ok)) {
          isVariantSyncPlaying = false;
        } else {
          mainWipeCtrl.ensureLoop();
        }
      }
      syncPlayButtonLabel();
    }

    $('select-variant-a').addEventListener('change', e => { variantA = e.target.value; updateVariantPairSelection(); });
    $('select-variant-b').addEventListener('change', e => { variantB = e.target.value; updateVariantPairSelection(); });
    $('btn-swap-ab').addEventListener('click', () => {
      const tmp = variantA; variantA = variantB; variantB = tmp;
      updateVariantPairSelection();
    });

    function refreshMediaAvailabilityUI() {
      const hasVariants = (activeReport.variants || []).length > 0;
      const isHttp = location.protocol.startsWith('http');
      const mediaReady = serverAvailable || localMediaAvailable || isHttp;
      if (!hasVariants || !mediaReady) {
        $('shared-single-file-banner').hidden = false;
        $('compare-interactive-body').hidden = true;
      } else {
        $('shared-single-file-banner').hidden = true;
        $('compare-interactive-body').hidden = false;
      }
    }

    function collectOpticalFlowWarnFrames(lane) {
      if (Array.isArray(lane.warning_frames) && lane.warning_frames.length) {
        return lane.warning_frames;
      }
      return (lane.evidence || [])
        .filter(e => Number.isFinite(e.frame) && Number.isFinite(e.psnr_tm1) && Number.isFinite(e.psnr_tm3) && e.psnr_tm3 > e.psnr_tm1)
        .map(e => e.frame);
    }

    function describeJitterPatternReasons(jit) {
      if (!jit) return { errorReasons: [], warnReasons: [] };
      const errorReasons = [];
      const warnReasons = [];
      const rp = jit.range_pixels || {};
      const outOfRange = (
        (Number.isFinite(rp.min_x) && rp.min_x < -0.500001)
        || (Number.isFinite(rp.max_x) && rp.max_x > 0.500001)
        || (Number.isFinite(rp.min_y) && rp.min_y < -0.500001)
        || (Number.isFinite(rp.max_y) && rp.max_y > 0.500001)
      );
      if (outOfRange) {
        errorReasons.push('Out of [-0.5, 0.5]');
      }
      const sp = jit.span_pixels || {};
      if ((jit.phase_length || 0) >= 4 && ((Number.isFinite(sp.x) && sp.x < 0.5) || (Number.isFinite(sp.y) && sp.y < 0.5))) {
        errorReasons.push(`Low span (${Number(sp.x || 0).toFixed(3)}×${Number(sp.y || 0).toFixed(3)} px)`);
      }
      const hasWinQuadDeg = jit.min_window_quadrants != null && jit.min_window_quadrants <= 1;
      const hasWinCentDeg = jit.max_window_centroid_pixels != null && jit.max_window_centroid_pixels >= 0.25;
      if (hasWinQuadDeg || hasWinCentDeg) {
        const degParts = [];
        if (hasWinQuadDeg) degParts.push(`${jit.min_window_quadrants}/4 win quads`);
        if (hasWinCentDeg) degParts.push(`win centroid ${Number(jit.max_window_centroid_pixels).toFixed(3)} px`);
        errorReasons.push(`Temporal degeneration (${degParts.join(', ')})`);
      }

      const targetLen = jit.target_phase_length || 32;
      if (jit.unique_count != null && jit.unique_count < targetLen) {
        warnReasons.push(`${jit.unique_count}/${targetLen} unique samples`);
      } else if (jit.phase_length != null && jit.phase_length < targetLen) {
        warnReasons.push(`Phase ${jit.phase_length} < ${targetLen}`);
      }
      if (jit.quadrants != null && (jit.phase_length || 0) >= 4 && jit.quadrants < 4) {
        warnReasons.push(`${jit.quadrants}/4 quadrants`);
      }
      if (!hasWinQuadDeg && jit.min_window_quadrants != null && jit.min_window_quadrants < 4) {
        warnReasons.push(`${jit.min_window_quadrants}/4 win quads`);
      }
      if (!hasWinCentDeg && jit.max_window_centroid_pixels != null && jit.max_window_centroid_pixels > 0.15) {
        warnReasons.push(`Win centroid ${Number(jit.max_window_centroid_pixels).toFixed(3)} px`);
      }
      if (jit.minimum_spacing_pixels != null && jit.minimum_spacing_pixels < 0.04) {
        warnReasons.push(`Min spacing ${Number(jit.minimum_spacing_pixels).toFixed(4)} px`);
      }
      if (jit.repeat_frequency_cv != null && jit.repeat_frequency_cv > 0.25) {
        warnReasons.push(`Repeat CV ${Number(jit.repeat_frequency_cv).toFixed(3)}`);
      }
      return { errorReasons, warnReasons };
    }

    function renderJitterPatternDetails(jit) {
      if (!jit || !Array.isArray(jit.sample_points) || !jit.sample_points.length) return '';
      const pts = jit.sample_points.filter(p => Number.isFinite(p.x) && Number.isFinite(p.y));
      if (!pts.length) return '';
      const maxCoord = Math.max(0, ...pts.map(p => Math.max(Math.abs(p.x), Math.abs(p.y))));
      const maxAbs = Math.max(0.55, maxCoord + 0.06);
      const size = 320, pad = 34;
      const plotSpan = size - 2 * pad;
      const toX = x => pad + ((x + maxAbs) / (2 * maxAbs)) * plotSpan;
      const toY = y => pad + ((y + maxAbs) / (2 * maxAbs)) * plotSpan;
      const boxMinX = toX(-0.5), boxMaxX = toX(0.5);
      const boxMinY = toY(-0.5), boxMaxY = toY(0.5);
      const innerMinX = toX(-0.25), innerMaxX = toX(0.25);
      const innerMinY = toY(-0.25), innerMaxY = toY(0.25);
      const zeroX = toX(0), zeroY = toY(0);
      const poly = pts.map(p => `${toX(p.x).toFixed(1)},${toY(p.y).toFixed(1)}`).join(' ');
      const palette = ['#2563eb', '#0891b2', '#16a34a', '#7c3aed', '#db2777', '#ea580c', '#4f46e5', '#0d9488'];
      const circles = pts.map((p, i) => {
        const outOfBounds = Math.abs(p.x) > 0.500001 || Math.abs(p.y) > 0.500001;
        const color = outOfBounds ? '#dc2626' : palette[i % palette.length];
        const cx = toX(p.x).toFixed(1), cy = toY(p.y).toFixed(1);
        return `
          <g>
            <circle cx="${cx}" cy="${cy}" r="${outOfBounds ? 5 : 4}" fill="${color}" stroke="#0f172a" stroke-width="0.9">
              <title>Sample #${esc(p.index)} (frame ${esc(p.frame)}): x=${Number(p.x).toFixed(4)} px, y=${Number(p.y).toFixed(4)} px</title>
            </circle>
            <text x="${(Number(cx) + 5.5).toFixed(1)}" y="${(Number(cy) - 4).toFixed(1)}" fill="#334155" font-size="9.5" font-weight="600">${esc(p.index)}</text>
          </g>
        `;
      }).join('');
      const meanX = jit.mean_pixels && Number.isFinite(jit.mean_pixels.x) ? jit.mean_pixels.x : 0;
      const meanY = jit.mean_pixels && Number.isFinite(jit.mean_pixels.y) ? jit.mean_pixels.y : 0;
      const pStatus = String(jit.pattern_status || 'pass').toLowerCase();
      const targetLen = jit.target_phase_length || 32;
      const { errorReasons, warnReasons } = describeJitterPatternReasons(jit);
      const badgeCls = pStatus === 'error' ? 'fail' : (pStatus === 'warning' ? 'warn' : (pStatus === 'unjittered' ? '' : 'pass'));
      const badgeLabel = pStatus === 'error'
        ? `FAIL · ${esc(errorReasons.length ? errorReasons.join(' · ') : 'Invalid jitter pattern')}`
        : pStatus === 'warning'
          ? `WARNING · ${esc(warnReasons.length ? warnReasons.join(' · ') : `${jit.unique_count}/${targetLen} unique samples`)}`
          : pStatus === 'unjittered'
            ? 'UNJITTERED (0, 0)'
            : `PASS · ${esc(jit.unique_count)} samples in [-0.5, 0.5]`;
      const rowsHtml = pts.map(p => `
        <tr>
          <td><code>#${esc(p.index)}</code></td>
          <td><code>${esc(p.frame)}</code></td>
          <td><code>${Number(p.x) >= 0 ? '+' : ''}${Number(p.x).toFixed(5)}</code></td>
          <td><code>${Number(p.y) >= 0 ? '+' : ''}${Number(p.y).toFixed(5)}</code></td>
        </tr>
      `).join('');
      const frameSamples = Array.isArray(jit.frame_samples) ? jit.frame_samples : [];
      const frameRowsHtml = frameSamples.map(fs => `
        <tr>
          <td><code>${esc(fs.frame)}</code></td>
          <td><code>${Number(fs.x) >= 0 ? '+' : ''}${Number(fs.x).toFixed(5)}</code></td>
          <td><code>${Number(fs.y) >= 0 ? '+' : ''}${Number(fs.y).toFixed(5)}</code></td>
          <td><code>${esc(fs.source || '—')}</code></td>
        </tr>
      `).join('');
      const winSummaryBadge = jit.min_window_quadrants != null
        ? ` · Win Quads: <code>${esc(jit.min_window_quadrants)}/4</code> (w=<code>${esc(jit.temporal_window_frames)}</code>)`
        : '';
      const srcCounts = jit.source_counts && typeof jit.source_counts === 'object'
        ? Object.entries(jit.source_counts)
            .filter(([, cnt]) => Number(cnt) > 0)
            .map(([k, cnt]) => `<code>${esc(k)}:${esc(cnt)}</code>`)
            .join(' ')
        : '';
      const temporalMetaHtml = (
        jit.min_window_quadrants != null
        || jit.max_window_centroid_pixels != null
        || jit.repeat_frequency_cv != null
        || srcCounts
      ) ? `
        <div>
          ${jit.min_window_quadrants != null ? `<strong>Sliding Window (${esc(jit.temporal_window_frames)} frames):</strong> min quadrants <code>${esc(jit.min_window_quadrants)}/4</code>${jit.worst_window_start_frame != null && jit.min_window_quadrants < 4 ? ` (first @ frame <code>${esc(jit.worst_window_start_frame)}</code>)` : ''}` : ''}
          ${jit.max_window_centroid_pixels != null ? ` · <strong>Max Window Centroid:</strong> <code>${Number(jit.max_window_centroid_pixels).toFixed(4)} px</code>` : ''}
          ${jit.repeat_frequency_cv != null ? ` · <strong>Repeat CV:</strong> <code>${Number(jit.repeat_frequency_cv).toFixed(4)}</code>` : ''}
          ${srcCounts ? ` · <strong>Sources:</strong> ${srcCounts}` : ''}
        </div>
      ` : '';
      return `
        <details class="of-psnr-details">
          <summary>
            <span><span class="of-caret">▶</span><strong>Jitter Sample Pattern Plot</strong> (<code>[-0.5, +0.5]</code> render-pixel space)</span>
            <span style="display:inline-flex;flex-wrap:wrap;align-items:center;gap:8px;">
              <span class="badge ${badgeCls}">${badgeLabel}</span>
              <span style="font-size:12px;color:var(--muted);">
                Phase: <code>${esc(jit.phase_length)}</code> · Unique: <code>${esc(jit.unique_count)}</code> (target ≥ <code>${esc(targetLen)}</code>)
                · Quadrants: <code>${esc(jit.quadrants)}/4</code>${winSummaryBadge}
              </span>
            </span>
          </summary>
          <div class="of-psnr-body" style="display:grid;grid-template-columns:minmax(280px, 340px) minmax(0, 1fr);gap:18px;align-items:start;">
            <div style="border:1px solid var(--line);border-radius:8px;padding:8px;background:#f8fafc;">
              <svg viewBox="0 0 ${size} ${size}" style="width:100%;max-width:320px;margin:0 auto;display:block;background:#ffffff;border-radius:6px;">
                <rect x="${boxMinX.toFixed(1)}" y="${boxMinY.toFixed(1)}" width="${(boxMaxX - boxMinX).toFixed(1)}" height="${(boxMaxY - boxMinY).toFixed(1)}" fill="#f8fafc" stroke="#334155" stroke-width="1.5"/>
                <rect x="${innerMinX.toFixed(1)}" y="${innerMinY.toFixed(1)}" width="${(innerMaxX - innerMinX).toFixed(1)}" height="${(innerMaxY - innerMinY).toFixed(1)}" fill="none" stroke="#94a3b8" stroke-width="1" stroke-dasharray="4 3"/>
                <line x1="${boxMinX.toFixed(1)}" y1="${zeroY.toFixed(1)}" x2="${boxMaxX.toFixed(1)}" y2="${zeroY.toFixed(1)}" stroke="#cbd5e1" stroke-width="1"/>
                <line x1="${zeroX.toFixed(1)}" y1="${boxMinY.toFixed(1)}" x2="${zeroX.toFixed(1)}" y2="${boxMaxY.toFixed(1)}" stroke="#cbd5e1" stroke-width="1"/>
                <polyline fill="none" stroke="#cbd5e1" stroke-width="1" points="${poly}"/>
                <circle cx="${toX(meanX).toFixed(1)}" cy="${toY(meanY).toFixed(1)}" r="4.5" fill="none" stroke="#f59e0b" stroke-width="1.5">
                  <title>Sequence centroid: (${meanX.toFixed(4)}, ${meanY.toFixed(4)}) px</title>
                </circle>
                ${circles}
                <text x="${boxMinX.toFixed(1)}" y="${(boxMaxY + 14).toFixed(1)}" fill="#64748b" font-size="10" text-anchor="middle">-0.5</text>
                <text x="${zeroX.toFixed(1)}" y="${(boxMaxY + 14).toFixed(1)}" fill="#64748b" font-size="10" text-anchor="middle">0.0</text>
                <text x="${boxMaxX.toFixed(1)}" y="${(boxMaxY + 14).toFixed(1)}" fill="#64748b" font-size="10" text-anchor="middle">+0.5</text>
                <text x="${(boxMinX - 6).toFixed(1)}" y="${(boxMinY + 4).toFixed(1)}" fill="#64748b" font-size="10" text-anchor="end">-0.5</text>
                <text x="${(boxMinX - 6).toFixed(1)}" y="${(zeroY + 4).toFixed(1)}" fill="#64748b" font-size="10" text-anchor="end">0.0</text>
                <text x="${(boxMinX - 6).toFixed(1)}" y="${(boxMaxY + 4).toFixed(1)}" fill="#64748b" font-size="10" text-anchor="end">+0.5</text>
                <text x="${zeroX.toFixed(1)}" y="${(size - 4).toFixed(1)}" fill="#475569" font-size="10.5" font-weight="600" text-anchor="middle">jitter x (LR px)</text>
              </svg>
            </div>
            <div style="display:flex;flex-direction:column;gap:10px;min-width:0;">
              <div style="font-size:12.5px;color:var(--text-secondary);line-height:1.6;">
                <div><strong>Solid outer box:</strong> <code>[-0.5, +0.5]</code> LR pixel boundary · <strong>Dashed inner box:</strong> <code>[-0.25, +0.25]</code> 2×2 HR subpixel quad</div>
                <div>
                  <strong>Range X:</strong> <code>[${jit.range_pixels ? Number(jit.range_pixels.min_x).toFixed(4) : '—'}, ${jit.range_pixels ? Number(jit.range_pixels.max_x).toFixed(4) : '—'}]</code> px (span <code>${jit.span_pixels ? Number(jit.span_pixels.x).toFixed(4) : '—'}</code>)
                  · <strong>Range Y:</strong> <code>[${jit.range_pixels ? Number(jit.range_pixels.min_y).toFixed(4) : '—'}, ${jit.range_pixels ? Number(jit.range_pixels.max_y).toFixed(4) : '—'}]</code> px (span <code>${jit.span_pixels ? Number(jit.span_pixels.y).toFixed(4) : '—'}</code>)
                </div>
                <div>
                  <strong>Centroid:</strong> <code>(${meanX.toFixed(4)}, ${meanY.toFixed(4)})</code> px
                  · <strong>Min Nearest Spacing:</strong> <code>${jit.minimum_spacing_pixels != null ? Number(jit.minimum_spacing_pixels).toFixed(4) + ' px' : '—'}</code>
                  · <strong>X/Y Correlation:</strong> <code>${jit.xy_correlation != null ? Number(jit.xy_correlation).toFixed(4) : '—'}</code>
                </div>
                ${temporalMetaHtml}
              </div>
              <div class="table-wrap" style="max-height:210px;overflow-y:auto;">
                <table class="data-table">
                  <thead><tr><th>Phase #</th><th>First Frame</th><th>Jitter X (px)</th><th>Jitter Y (px)</th></tr></thead>
                  <tbody>${rowsHtml}</tbody>
                </table>
              </div>
              ${frameRowsHtml ? `
                <details style="font-size:12px;">
                  <summary style="cursor:pointer;font-weight:600;color:var(--accent);">Show Sequence Frame Order (${frameSamples.length} frame(s))</summary>
                  <div class="table-wrap" style="max-height:190px;overflow-y:auto;margin-top:6px;">
                    <table class="data-table">
                      <thead><tr><th>Frame</th><th>Jitter X (px)</th><th>Jitter Y (px)</th><th>Source Field</th></tr></thead>
                      <tbody>${frameRowsHtml}</tbody>
                    </table>
                  </div>
                </details>
              ` : ''}
            </div>
          </div>
        </details>
      `;
    }

    function resolveJitVideoDisplay(v, jitterVerification, jitAgg) {
      if (!v) return { label: '', badgeHtml: '' };
      if (Array.isArray(v.jitter_scale)) {
        const cls = v.variant_id === 'documented_1_1' ? 'pass' : 'accent';
        let label = v.label || v.variant_id;
        const jv = jitterVerification || {};
        const noJitter = (jitAgg && jitAgg.has_nonzero_jitter === false)
          || (jv.declared_state === 'unjittered' && jv.observed_pixel_state !== 'jittered');
        if (v.variant_id === 'documented_1_1' && noJitter && label === 'Unjittered (Documented JitterScale [1, 1])') {
          label = 'Documented JitterScale [1, 1] (Zero-Jitter No-Op)';
        }
        return {
          label,
          badgeHtml: `<span class="badge ${cls}">JitterScale [${esc(v.jitter_scale.join(', '))}]</span>`,
        };
      }
      if (v.badge_label) {
        const tone = v.badge_tone === 'fail' ? ' fail' : (v.badge_tone === 'warn' ? ' warn' : (v.badge_tone === 'pass' ? ' pass' : ''));
        return {
          label: v.label || v.variant_id,
          badgeHtml: `<span class="badge${tone}">${esc(v.badge_label)}</span>`,
        };
      }
      const jv = jitterVerification || {};
      const declared = jv.declared_state;
      const observed = jv.observed_pixel_state;
      const noJitter = (jitAgg && jitAgg.has_nonzero_jitter === false) || declared === 'unjittered';
      if (observed === 'unjittered' && !noJitter) {
        return {
          label: 'Raw Input (Observed Unjittered, Non-Zero Metadata)',
          badgeHtml: '<span class="badge fail">Raw (Observed Unjittered)</span>',
        };
      }
      if (observed === 'jittered' && noJitter) {
        return {
          label: 'Raw Input (Observed Jittered, Declared Unjittered)',
          badgeHtml: '<span class="badge fail">Raw (Observed Jittered)</span>',
        };
      }
      if (noJitter) {
        return {
          label: 'Raw Input (Unjittered)',
          badgeHtml: '<span class="badge">Raw (Unjittered)</span>',
        };
      }
      return {
        label: v.label || 'Raw Input (Jittered)',
        badgeHtml: '<span class="badge warn">Raw (Jittered)</span>',
      };
    }

    function renderNssDiagnosticsDetails(diag, jitterVerification) {
      if (!diag || typeof diag !== 'object') return '';
      const dStatus = String(diag.status || 'generated').toLowerCase();
      const winMode = String(diag.window_mode || 'full_timeline');
      const diagWarnings = Array.isArray(diag.warnings) ? diag.warnings : [];
      const badgeCls = dStatus === 'blocked' ? 'fail' : (winMode === 'aligned_subset' || diagWarnings.length > 0 ? 'warn' : 'pass');
      const badgeText = dStatus === 'blocked'
        ? 'BLOCKED'
        : winMode === 'aligned_subset'
          ? 'ALIGNED SUBSET'
          : diagWarnings.length > 0
            ? `GENERATED (${diagWarnings.length} warning(s))`
            : 'GENERATED';
      const interp = diag.interpretation || {};
      const overall = interp.overall || {};
      const expObj = diag.exposure || {};
      const frames = Array.isArray(diag.frames) ? diag.frames : [];
      const agg = diag.aggregate || {};
      const selectedFrames = Array.isArray(diag.selected_frames) ? diag.selected_frames : [];
      const frameSpanText = selectedFrames.length
        ? `${esc(selectedFrames[0])}..${esc(selectedFrames[selectedFrames.length - 1])} (${selectedFrames.length} frame(s))`
        : '0 frames';

      if (dStatus === 'blocked') {
        const blockList = Array.isArray(interp.blocking_errors) ? interp.blocking_errors : [];
        return `
          <details class="of-psnr-details">
            <summary>
              <span><span class="of-caret">▶</span><strong>NSS Offline Pixel Diagnostics</strong></span>
              <span class="badge fail">BLOCKED</span>
            </summary>
            <div class="of-psnr-body" style="display:flex;flex-direction:column;gap:8px;font-size:12.5px;">
              <div><strong>Assessment:</strong> <code>${esc(overall.assessment || 'preflight_blocked')}</code> — ${esc(overall.meaning || '')}</div>
              ${blockList.map(b => `<div>• <code>${esc(b.check_id)}</code> (${esc(b.path || '.')}): ${esc(b.message)}</div>`).join('')}
            </div>
          </details>
        `;
      }

      const subsetBanner = winMode === 'aligned_subset'
        ? `<div style="padding:8px 12px;border:1px solid var(--warn-border);border-left:3px solid #d97706;background:var(--warn-bg);border-radius:6px;font-size:12.5px;color:#92400e;">
             <strong>In-Memory Aligned Subset Diagnostics:</strong> The full dataset has frame-alignment errors, so pixel diagnostics were generated read-only on contiguous aligned frames <code>${frameSpanText}</code> without modifying or copying the source dataset.
           </div>`
        : '';

      const renderImgCard = (rawSrc, caption) => {
        const safeSrc = safeRelPngSrc(rawSrc);
        if (!safeSrc) return '';
        return `
          <figure style="margin:0;border:1px solid var(--line);border-radius:7px;padding:8px;background:#f8fafc;">
            <a href="${esc(safeSrc)}" target="_blank" rel="noopener noreferrer" title="Open full-resolution diagnostic PNG">
              <img src="${esc(safeSrc)}" alt="${esc(caption)}" loading="lazy" style="width:100%;height:auto;display:block;border-radius:4px;background:#0f172a;">
            </a>
            <figcaption style="margin-top:6px;font-size:11.5px;color:var(--text-secondary);">${caption}</figcaption>
          </figure>
        `;
      };

      const histInterp = interp.histogram;
      const histAgg = agg.histogram || {};
      const histFramesHtml = frames
        .filter(f => f && f.histogram && f.histogram.artifact)
        .map(f => renderImgCard(
          f.histogram.artifact,
          `Frame <code>${esc(f.frame)}</code> · Exposure <code>${Number(f.exposure).toPrecision(4)}</code> (${esc(f.exposure_source)}) · Dark <code>${(Number(f.histogram.dark_fraction || 0) * 100).toFixed(1)}%</code> · Bright <code>${(Number(f.histogram.bright_fraction || 0) * 100).toFixed(1)}%</code>`
        ))
        .join('');
      const histSection = histInterp ? `
        <div style="border-top:1px solid var(--line);padding-top:12px;display:flex;flex-direction:column;gap:10px;">
          <div style="font-size:13px;">
            <strong>1. Exposure &amp; Karis Luminance Histogram</strong>
            · <span class="badge ${histInterp.assessment === 'input_value_anomalies_detected' ? 'warn' : 'pass'}">${esc(histInterp.assessment)}</span>
            · Exposure source: <code>${esc(expObj.source || 'sequence metadata')}</code>${expObj.override ? ` (<code>${esc(expObj.value)}</code>)` : ''}
          </div>
          <div style="font-size:12.5px;color:var(--text-secondary);">
            ${esc(histInterp.meaning)}
            <div style="margin-top:3px;color:var(--muted);"><em>Panels (L→R):</em> Tonemapped raw input (without unjittering) | 64-bin BT.709 luminance histogram. ${esc(histInterp.does_not_mean)}</div>
          </div>
          <div style="display:grid;grid-template-columns:repeat(auto-fit, minmax(300px, 1fr));gap:12px;">
            ${histAgg.artifact ? renderImgCard(histAgg.artifact, `Aggregate 64-bin Luminance Histogram · Dark <code>${(Number(histAgg.dark_fraction || 0) * 100).toFixed(1)}%</code> · Bright <code>${(Number(histAgg.bright_fraction || 0) * 100).toFixed(1)}%</code>`) : ''}
            ${histFramesHtml}
          </div>
        </div>
      ` : '';

      const jitInterp = interp.jitter;
      const jitAgg = agg.jitter || {};
      const validJitVideos = (Array.isArray(jitAgg.videos) ? jitAgg.videos : []).filter(v => v && safeRelMp4Src(v.artifact));
      const hasExtraJitVariants = validJitVideos.some(v => v.variant_id !== 'raw_jittered' && v.variant_id !== 'documented_1_1');
      const jvObj = jitterVerification || {};
      const isNoJitterSeq = jitAgg.has_nonzero_jitter === false
        || (jvObj.declared_state === 'unjittered' && jvObj.observed_pixel_state !== 'jittered');
      let jitMeaningText = (jitInterp && jitInterp.meaning) || jitAgg.interpretation || '';
      if (isNoJitterSeq && jitMeaningText.includes('(raw jittered, documented [1, 1] unjittered, and variant JitterScale unjittered)')) {
        jitMeaningText = `Generated ${validJitVideos.length} jitter visualization video(s) (raw unjittered input and documented [1, 1] zero-jitter reference).`;
      }
      const jitCompareTitle = hasExtraJitVariants
        ? '2. Jitter Visualization Videos (A/B Compare: Raw vs. Documented vs. Variant JitterScale)'
        : '2. Jitter Visualization Videos (A/B Compare: Raw Input vs. Documented [1, 1])';
      const jitOptionsHtml = validJitVideos
        .map(v => {
          const disp = resolveJitVideoDisplay(v, jitterVerification, jitAgg);
          return `<option value="${esc(v.variant_id)}">${esc(disp.label || v.variant_id)}</option>`;
        })
        .join('');
      const jitSection = (jitInterp || validJitVideos.length > 0) ? `
        <div style="border-top:1px solid var(--line);padding-top:12px;display:flex;flex-direction:column;gap:10px;">
          <div style="display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:8px;font-size:13px;">
            <div>
              <strong>${jitCompareTitle}</strong>
              ${jitInterp && jitInterp.assessment ? ` · <span class="badge pass">${esc(jitInterp.assessment)}</span>` : ''}
            </div>
          </div>
          <div style="font-size:12.5px;color:var(--text-secondary);">
            ${esc(jitMeaningText)}
            ${jitInterp && jitInterp.does_not_mean ? `<div style="margin-top:3px;color:var(--muted);"><em>Interpretation limit:</em> ${esc(jitInterp.does_not_mean)}</div>` : ''}
          </div>
          ${validJitVideos.length > 0 ? `
            <div style="border:1px solid var(--line-strong);border-radius:8px;overflow:hidden;background:#ffffff;">
              <div class="compare-selector-bar">
                <div class="ab-selector-grid">
                  <div class="slot-card slot-card-a">
                    <div class="slot-picker">
                      <span class="slot-tag slot-a">A</span>
                      <span class="slot-role-label">Left / Ref</span>
                      <select id="jit-select-a" aria-label="Jitter Reference Video A">${jitOptionsHtml}</select>
                    </div>
                    <div class="slot-diff-params" id="jit-params-a"></div>
                  </div>
                  <div style="display:flex;align-items:center;">
                    <button type="button" id="jit-btn-swap-ab" title="Swap Video A and Video B" style="height:36px;font-weight:550;color:var(--text-secondary);">⇄ Swap A/B</button>
                  </div>
                  <div class="slot-card slot-card-b">
                    <div class="slot-picker">
                      <span class="slot-tag slot-b">B</span>
                      <span class="slot-role-label">Right / Cand</span>
                      <select id="jit-select-b" aria-label="Jitter Candidate Video B">${jitOptionsHtml}</select>
                    </div>
                    <div class="slot-diff-params" id="jit-params-b"></div>
                  </div>
                </div>
              </div>
              <div class="wipe-toolbar">
                <button type="button" id="jit-btn-play" class="btn-primary">▶ Play Sync</button>
                <label style="display:inline-flex;align-items:center;gap:6px;font-size:12.5px;color:var(--text-secondary);font-weight:550;">
                  Speed
                  <select id="jit-select-speed" style="width:78px;">
                    <option value="0.25">0.25×</option>
                    <option value="0.5">0.5×</option>
                    <option value="1" selected>1.0×</option>
                  </select>
                </label>
                <label style="display:inline-flex;align-items:center;gap:6px;font-size:12.5px;color:var(--text-secondary);font-weight:550;">
                  Layout
                  <select id="jit-select-layout" style="width:185px;">
                    <option value="wipe" selected>Split-Screen Wipe (A ⟷ B)</option>
                    <option value="sbs">Side-by-Side (A | B)</option>
                  </select>
                </label>
                <div id="jit-wipe-slider-ctl" style="display:inline-flex;align-items:center;gap:8px;">
                  <span style="font-size:12px;color:var(--muted);font-weight:550;">Wipe Split</span>
                  <button type="button" class="btn-sm" id="jit-btn-split-50" title="Reset split to 50%">50%</button>
                  <input id="jit-wipe-split-range" type="range" min="0" max="100" step="0.5" value="50" style="width:130px;accent-color:var(--ink-btn);">
                  <code id="jit-wipe-split-label">50%</code>
                </div>
                <button type="button" id="jit-btn-blink-ab" title="Click to toggle full-frame Video A and Video B">Blink A ↔ B</button>
                <div style="display:inline-flex;align-items:center;gap:6px;margin-left:auto;">
                  <span style="font-size:12px;color:var(--muted);font-weight:550;">Zoom</span>
                  <button type="button" class="btn-sm" id="jit-btn-reset-zoom">100%</button>
                  <input id="jit-wipe-zoom-range" type="range" min="50" max="800" step="10" value="100" style="width:110px;accent-color:var(--accent);">
                  <code id="jit-wipe-zoom-label">100%</code>
                </div>
              </div>
              <div class="wipe-stage-wrap">
                <video id="jit-video-a" class="wipe-decoder-video" muted loop playsinline preload="auto"></video>
                <video id="jit-video-b" class="wipe-decoder-video" muted loop playsinline preload="auto"></video>
                <div class="wipe-viewport" id="jit-wipe-viewport">
                  <div class="wipe-corner-label left" id="jit-wipe-label-a">A</div>
                  <div class="wipe-corner-label right" id="jit-wipe-label-b">B</div>
                  <canvas id="jit-wipe-canvas" class="wipe-canvas"></canvas>
                  <div class="wipe-divider" id="jit-wipe-divider" style="left: 50%;">
                    <div class="wipe-handle">⟷</div>
                  </div>
                </div>
                <div class="sbs-grid" id="jit-sbs-viewport" hidden>
                  <div class="sbs-box">
                    <div class="sbs-box-head"><strong id="jit-sbs-label-a">A</strong><span class="badge" id="jit-sbs-badge-a">Reference</span></div>
                    <canvas id="jit-sbs-canvas-a" class="sbs-canvas"></canvas>
                  </div>
                  <div class="sbs-box">
                    <div class="sbs-box-head"><strong id="jit-sbs-label-b">B</strong><span class="badge" id="jit-sbs-badge-b">Candidate</span></div>
                    <canvas id="jit-sbs-canvas-b" class="sbs-canvas"></canvas>
                  </div>
                </div>
              </div>
            </div>
          ` : '<div style="font-size:12px;color:var(--muted);">No jitter visualization videos generated.</div>'}
        </div>
      ` : '';

      return `
        <details class="of-psnr-details">
          <summary>
            <span><span class="of-caret">▶</span><strong>NSS Offline Pixel Diagnostics</strong> (Exposure Histogram &amp; Jitter Visualization Videos)</span>
            <span style="display:inline-flex;flex-wrap:wrap;align-items:center;gap:8px;">
              <span class="badge ${badgeCls}">${badgeText}</span>
              <span style="font-size:12px;color:var(--muted);">Frames: <code>${frameSpanText}</code> · Artifacts: <code>${esc((diag.summary || {}).artifacts ?? 0)}</code></span>
            </span>
          </summary>
          <div class="of-psnr-body" style="display:flex;flex-direction:column;gap:14px;">
            ${subsetBanner}
            <div style="font-size:12.5px;color:var(--text-secondary);">
              <strong>Overall Assessment (<code>${esc(overall.assessment || 'n/a')}</code>):</strong> ${esc(overall.meaning || '')}
            </div>
            ${histSection}
            ${jitSection}
          </div>
        </details>
      `;
    }

    function renderDepthPreviewsDetails(dv) {
      const previews = (dv && Array.isArray(dv.preview_artifacts)) ? dv.preview_artifacts : [];
      if (!previews.length) return '';
      const cards = previews.map(item => {
        const safeSrc = safeRelPngSrc(item.path);
        if (!safeSrc) return '';
        return `
          <figure style="margin:0;border:1px solid var(--line);border-radius:7px;padding:8px;background:#f8fafc;">
            <a href="${esc(safeSrc)}" target="_blank" rel="noopener noreferrer" title="Open full-resolution Depth preview PNG">
              <img src="${esc(safeSrc)}" alt="Frame ${esc(item.frame)} Depth preview" loading="lazy" style="width:100%;height:auto;display:block;border-radius:4px;background:#0f172a;">
            </a>
            <figcaption style="margin-top:6px;font-size:11.5px;color:var(--text-secondary);">
              Frame <code>${esc(item.frame)}</code> · Declared <code>ReverseZ=${esc(item.declared_reverse_z)}</code> · Raw <code>[${esc(item.min)}, ${esc(item.max)}]</code> · P1..P99 <code>[${esc(item.p01)}, ${esc(item.p99)}]</code>
            </figcaption>
          </figure>
        `;
      }).filter(Boolean).join('');
      if (!cards) return '';
      const declBadge = dv.declared_reverse_z === true
        ? '<span class="badge pass">Declared ReverseZ = true</span>'
        : dv.declared_reverse_z === false
          ? '<span class="badge accent">Declared ReverseZ = false</span>'
          : '<span class="badge warn">Declared ReverseZ missing/invalid</span>';
      return `
        <details class="of-psnr-details">
          <summary>
            <span><span class="of-caret">▶</span><strong>Depth EXR Visual Previews &amp; ReverseZ Verification</strong></span>
            <span style="display:inline-flex;flex-wrap:wrap;align-items:center;gap:8px;">
              ${declBadge}
              <span style="font-size:12px;color:var(--muted);">${previews.length} sampled frame(s)</span>
            </span>
          </summary>
          <div class="of-psnr-body" style="display:flex;flex-direction:column;gap:10px;">
            <div style="font-size:12.5px;color:var(--text-secondary);">
              <strong>Visual Verification Rule:</strong>
              When <code>ReverseZ = true</code>, <strong>near foreground objects must look BRIGHT</strong> (closer to <code>1.0</code>) and <strong>far sky/background DARK</strong> (closer to <code>0.0</code>).
              When <code>ReverseZ = false</code>, <strong>near foreground objects must look DARK</strong> and <strong>far sky/background BRIGHT</strong>.
              (Left tile: raw linear <code>[0..1]</code>; Right tile: <code>[P1..P99]</code> contrast-stretched.)
            </div>
            <div style="display:grid;grid-template-columns:repeat(auto-fit,minmax(380px,1fr));gap:12px;">
              ${cards}
            </div>
          </div>
        </details>
      `;
    }

    function renderOpticalFlowDetails(lanes, vqaResolution) {
      if (!lanes || !lanes.length) return '';
      let htmlOut = '';
      lanes.forEach(lane => {
        const pts = (lane.evidence || []).filter(e => Number.isFinite(e.frame) && Number.isFinite(e.psnr_tm1) && Number.isFinite(e.psnr_tm3));
        if (!pts.length) return;
        const w = 760, h = 190, padL = 44, padR = 20, padT = 18, padB = 28;
        const minF = Math.min(...pts.map(p => p.frame)), maxF = Math.max(...pts.map(p => p.frame));
        const allPsnr = pts.flatMap(p => [p.psnr_tm1, p.psnr_tm3]);
        const minY = Math.floor(Math.min(...allPsnr) - 1), maxY = Math.ceil(Math.max(...allPsnr) + 1);
        const xOf = f => padL + ((f - minF) / Math.max(1, maxF - minF)) * (w - padL - padR);
        const yOf = v => h - padB - ((v - minY) / Math.max(1, maxY - minY)) * (h - padT - padB);
        const poly1 = pts.map(p => `${xOf(p.frame).toFixed(1)},${yOf(p.psnr_tm1).toFixed(1)}`).join(' ');
        const poly3 = pts.map(p => `${xOf(p.frame).toFixed(1)},${yOf(p.psnr_tm3).toFixed(1)}`).join(' ');
        const warnList = collectOpticalFlowWarnFrames(lane);
        const warnSet = new Set(warnList);
        const dots = pts.map(p => {
          const isWarn = warnSet.has(p.frame) || p.psnr_tm3 > p.psnr_tm1;
          return `<circle cx="${xOf(p.frame).toFixed(1)}" cy="${yOf(p.psnr_tm1).toFixed(1)}" r="${isWarn ? 4.5 : 2.5}" fill="${isWarn ? '#dc2626' : '#16a34a'}"><title>Frame ${esc(p.frame)}: TM1=${p.psnr_tm1.toFixed(2)} dB, TM3=${p.psnr_tm3.toFixed(2)} dB</title></circle>`;
        }).join('');
        const pairBadge = (warnList.length > 0 && vqaResolution)
          ? `<span class="badge pass">RESOLVED (Visual QA) · ${warnList.length} frame(s)</span>`
          : (warnList.length > 0
            ? `<span class="badge warn">ABNORMAL · ${warnList.length} warning(s)</span>`
            : `<span class="badge pass">NORMAL · 0 warnings</span>`);
        htmlOut += `
          <details class="of-psnr-details">
            <summary>
              <span><span class="of-caret">▶</span><strong>Optical Flow Pairing PSNR</strong> (<code>${esc(lane.name)}</code>)</span>
              <span style="display:inline-flex;flex-wrap:wrap;align-items:center;gap:8px;">
                ${pairBadge}
                <span style="font-size:12px;color:var(--muted);">
                  Compared: ${esc(lane.compared_frames)}/${esc(lane.frame_count)}
                  · <span style="color:#16a34a;font-weight:600;">■ TP1/TM1</span> vs <span style="color:#d97706;font-weight:600;">■ TP1/TM3</span>
                </span>
              </span>
            </summary>
            <div class="of-psnr-body">
              <svg viewBox="0 0 ${w} ${h}" style="width:100%;max-height:210px;display:block;">
                <line x1="${padL}" y1="${padT}" x2="${padL}" y2="${h - padB}" stroke="#cbd5e1"/>
                <line x1="${padL}" y1="${h - padB}" x2="${w - padR}" y2="${h - padB}" stroke="#cbd5e1"/>
                <text x="6" y="${padT + 8}" fill="#64748b" font-size="10">${maxY} dB</text>
                <text x="6" y="${h - padB}" fill="#64748b" font-size="10">${minY} dB</text>
                <polyline fill="none" stroke="#d97706" stroke-width="1.6" stroke-dasharray="4 3" points="${poly3}"/>
                <polyline fill="none" stroke="#16a34a" stroke-width="2" points="${poly1}"/>
                ${dots}
              </svg>
            </div>
          </details>
        `;
      });
      return htmlOut;
    }

    function renderWorkspaceReport(report) {
      const isValidationOnly = Boolean(report.validation_only)
        || (
          Boolean(report.pre_validation)
          && !report.replay_manifest
          && (!report.variants || report.variants.length === 0)
          && !report.post_validation
          && !report.video_manifest
        );
      $('page-title').textContent = isValidationOnly
        ? `${report.workspace_name || 'Dataset'} · Dataset Validation Report`
        : `${report.workspace_name || 'Dataset'} · Validation & Replay Report`;
      $('sec-overview-title').textContent = 'Pipeline Overview';
      $('sec-variants').hidden = isValidationOnly;
      $('sec-compare').hidden = isValidationOnly;
      document.querySelectorAll('#top-nav .nav-tab').forEach(btn => {
        if (btn.dataset.jump === 'sec-variants' || btn.dataset.jump === 'sec-compare') {
          btn.hidden = isValidationOnly;
        }
      });

      const backBtn = $('btn-back-batch');
      const safeBackHref = safeRelReportHref(report.parent_batch_report);
      if (safeBackHref) {
        backBtn.href = safeBackHref;
        backBtn.hidden = false;
      } else if (location.protocol.startsWith('http')) {
        const parentUrl = new URL('../index.html', location.href);
        const selfUrl = new URL('./index.html', location.href);
        if (parentUrl.pathname !== selfUrl.pathname) {
          fetch(parentUrl.href).then(r => r.ok ? r.text() : '').then(text => {
            if (text.includes('"mode": "batch"') || text.includes('"mode":"batch"')) {
              backBtn.href = '../index.html';
              backBtn.hidden = false;
            }
          }).catch(() => {});
        }
      }

      // 1. Pipeline Stages (4 Title-Case stages: Dataset Spec Check, <NSS|NFRU> Integration Validation, Dataset Replay, Video Generation)
      const stagesObj = report.stages || {};
      const stageDetails = report.stage_details || {};
      const specD = stageDetails.dataset_spec_check || {};
      const intD = stageDetails.integration_validation || {};
      const specStatus = stagesObj.dataset_spec_check || 'NOT_RUN';
      const intStatus = stagesObj.integration_validation || 'NOT_RUN';
      const replayStatus = stagesObj.dataset_replay || 'NOT_RUN';
      const videoStatus = stagesObj.video_generation || 'NOT_RUN';
      const integrationStageTitle = formatIntegrationStageLabel(report.sample);

      const post = report.post_validation;
      const postSum = (post && post.summary) || {};
      const postF = postSum.findings || {};
      const passVarsCount = (report.variants || []).filter(v => v.status === 'PASS').length;
      const totalVarsCount = (report.variants || []).length;
      let replayDetail = 'Not run in this workspace';
      if (report.replay_manifest && post) {
        const postSummaryPart = Array.isArray(post.variants)
          ? `${postSum.valid_variants || 0}/${postSum.total_variants || 0} valid EXR sets`
          : `${postSum.files_scanned || 0} output EXRs (${postF.errors || 0} errors)`;
        replayDetail = `${passVarsCount}/${totalVarsCount} variants PASS · ${postSummaryPart}`;
      } else if (report.replay_manifest) {
        replayDetail = `${passVarsCount}/${totalVarsCount} variants ${report.replay_manifest.status === 'DRY_RUN' ? 'DRY_RUN' : 'PASS'}`;
      } else if (post) {
        replayDetail = Array.isArray(post.variants)
          ? `${postSum.valid_variants || 0}/${postSum.total_variants || 0} valid EXR sets`
          : `${postF.errors || 0} errors, ${postF.warnings || 0} warnings · ${postSum.files_scanned || 0} EXRs`;
      }
      const preSeq0 = ((report.pre_validation || {}).sequences || [])[0] || {};
      const rr0 = preSeq0.replayable_range || null;
      const specPrefixNote = (rr0 && rr0.replayable && rr0.truncated)
        ? ` · Prefix ${rr0.contiguous_prefix_steps}/${rr0.declared_steps} steps (${rr0.first_frame}..${rr0.last_frame}) replayable`
        : '';
      if (replayDetail === 'Not run in this workspace' && specStatus === 'FAIL' && ((report.pre_validation || {}).replayable === false)) {
        replayDetail = 'Cannot replay — no valid contiguous prefix';
      }

      const stageDefs = [
        {
          name: '1. Dataset Spec Check',
          status: specStatus,
          detail: specStatus !== 'NOT_RUN'
            ? `${specD.errors || 0} errors, ${specD.warnings || 0} warnings · ${specD.files_scanned || 0} EXRs${specPrefixNote}`
            : 'Not run in this workspace'
        },
        {
          name: `2. ${integrationStageTitle}`,
          status: intStatus,
          detail: intStatus !== 'NOT_RUN'
            ? `${intD.errors || 0} errors, ${intD.warnings || 0} warnings${intD.candidate_variants ? ` · ${intD.candidate_variants} candidate variants` : ''}`
            : 'Not run in this workspace'
        },
        {
          name: '3. Dataset Replay',
          status: replayStatus,
          detail: replayDetail
        },
        {
          name: '4. Video Generation',
          status: videoStatus,
          detail: report.video_manifest
            ? `${((report.video_manifest.videos) || []).length} variant MP4s @ ${report.fps || 30} fps (${report.video_manifest.tonemap || 'auto'})`
            : (specStatus === 'FAIL' ? 'Cannot encode — Dataset Spec Check failed' : 'Not run in this workspace')
        }
      ];
      const visibleStageDefs = report.pipeline_mode === false
        ? stageDefs.filter(s => s.status !== 'NOT_RUN')
        : stageDefs;
      $('pipeline-stages').innerHTML = (visibleStageDefs.length ? visibleStageDefs : stageDefs).map(s => `
        <div class="stage-card">
          <div class="stage-top">
            <span class="stage-name">${esc(s.name)}</span>
            <span class="badge ${statusClass(s.status)}">${esc(s.status)}</span>
          </div>
          <div class="stage-detail">${esc(s.detail)}</div>
        </div>
      `).join('');

      // 2. Setup Variant Selectors & Frame Picker
      const variants = report.variants || [];
      const refVariants = report.reference_variants || [];
      const compareCandidates = [...variants, ...refVariants];
      const optionHtml = compareCandidates.map(v => {
        const lbl = v.is_reference
          ? `${v.display_label || v.variant_id} [REF]`
          : `${v.variant_id} [${v.status}]`;
        return `<option value="${esc(v.variant_id)}">${esc(lbl)}</option>`;
      }).join('');
      $('select-variant-a').innerHTML = optionHtml;
      $('select-variant-b').innerHTML = optionHtml;
      variantA = variants[0] ? variants[0].variant_id : (compareCandidates[0] ? compareCandidates[0].variant_id : null);
      variantB = (variants[1] || refVariants[0] || variants[0]) ? (variants[1] || refVariants[0] || variants[0]).variant_id : null;

      // Adapt Color Space toggle accurately to NSS (Karis HDR) vs NFRU HDR (Reinhard) vs NFRU LDR (no tonemap)
      const isNssSample = String(report.sample || '').toLowerCase() === 'nss';
      const hasHdrOrTmCandidate = isNssSample || compareCandidates.some(
        c => c.color_space === 'linear_hdr' || c.color_space === 'reinhard_tonemapped'
      );
      compareSupportsLinearToggle = hasHdrOrTmCandidate;
      if ($('btn-cs-tonemapped') && $('btn-cs-linear') && $('badge-cs-ldr')) {
        $('btn-cs-tonemapped').hidden = !hasHdrOrTmCandidate;
        $('btn-cs-linear').hidden = !hasHdrOrTmCandidate;
        $('badge-cs-ldr').hidden = hasHdrOrTmCandidate;
        if (hasHdrOrTmCandidate) {
          $('btn-cs-tonemapped').textContent = isNssSample ? 'Karis Tonemapped' : 'Reinhard Tonemapped';
          $('btn-cs-linear').textContent = 'Linear HDR';
        }
      }
      if (!hasHdrOrTmCandidate) {
        setCompareColorSpace('tonemapped', false);
      }

      const frames = report.frames || [];
      const maxFrame = Math.max(0, frames.length - 1);
      $('frame-number-input').max = String(maxFrame);
      $('frame-slider').max = String(maxFrame);
      $('frame-total-label').textContent = `/ ${maxFrame} (${frames.length} frames)`;
      currentFrameIdx = 0;

      if (report.comparison_video_rel) {
        $('tab-btn-grid').hidden = false;
        $('video-grid').src = report.comparison_video_rel;
      } else {
        $('tab-btn-grid').hidden = true;
      }

      // 3. Variant Comparison Matrix with Diff-Highlighted Columns
      $('variants-count-badge').textContent = `${variants.length} variant(s)`;
      const paramCols = [
        ['jitter_scale', 'JitterScale'],
        ['motion_vector_scale', 'MVScale'],
        ['reverse_z', 'Effective ReverseZ'],
        ['flip_depth', 'FlipDepth'],
        ['motion_vectors_jitter_cancellation', 'MV Jitter Cancel'],
        ['transpose_view_projection', 'Transpose VP'],
        ['exposure', 'Exposure'],
        ['tonemap', 'Tonemap']
      ];
      const varyingCols = new Set();
      if (variants.length > 1) {
        paramCols.forEach(([key]) => {
          const distinct = new Set(variants.map(v => JSON.stringify((v.parameters || {})[key])));
          if (distinct.size > 1) varyingCols.add(key);
        });
      }

      $('variants-thead').innerHTML = `
        <tr>
          <th>Compare</th>
          <th>Variant ID</th>
          <th>Replay</th>
          <th>Output EXR</th>
          ${paramCols.map(([k, label]) => `<th class="${varyingCols.has(k) ? 'diff-col' : ''}">${esc(label)}${varyingCols.has(k) ? ' ★' : ''}</th>`).join('')}
          <th>Saved EXRs</th>
          <th>Dimensions</th>
          <th>Inspect</th>
        </tr>
      `;
      const vTbody = $('variants-tbody');
      vTbody.innerHTML = '';
      variants.forEach((v, idx) => {
        const p = v.parameters || {};
        const pv = v.post_validation || {};
        const dims = pv.dimensions ? `${pv.dimensions.width}×${pv.dimensions.height}` : (v.video ? `${v.video.width}×${v.video.height}` : '—');
        const tr = document.createElement('tr');
        tr.dataset.vid = v.variant_id;
        tr.innerHTML = `
          <td>
            <button class="btn-sm btn-pick-a" data-vid="${esc(v.variant_id)}">Set A</button>
            <button class="btn-sm btn-pick-b" data-vid="${esc(v.variant_id)}">Set B</button>
          </td>
          <td><code>${esc(v.variant_id)}</code></td>
          <td><span class="badge ${statusClass(v.status)}">${esc(v.status)}</span></td>
          <td><span class="badge ${statusClass(pv.status || '—')}">${esc(pv.status || '—')}</span></td>
          ${paramCols.map(([k]) => {
            const val = p[k];
            const disp = typeof val === 'number' ? Number(val.toPrecision(6)) : val;
            return `<td class="${varyingCols.has(k) ? 'diff-col' : ''}"><code>${esc(disp)}</code></td>`;
          }).join('')}
          <td>${esc(v.saved_frame_count)} / ${esc(v.expected_saved_frames)}</td>
          <td><code>${esc(dims)}</code></td>
          <td>
            <button class="btn-sm btn-view-cfg" data-idx="${idx}">Config</button>
            <button class="btn-sm btn-view-log" data-idx="${idx}">Log</button>
          </td>
        `;
        vTbody.appendChild(tr);
      });
      vTbody.querySelectorAll('.btn-pick-a').forEach(b => b.addEventListener('click', () => {
        variantA = b.dataset.vid; updateVariantPairSelection();
      }));
      vTbody.querySelectorAll('.btn-pick-b').forEach(b => b.addEventListener('click', () => {
        variantB = b.dataset.vid; updateVariantPairSelection();
      }));
      vTbody.querySelectorAll('.btn-view-cfg').forEach(b => b.addEventListener('click', () => {
        const v = variants[Number(b.dataset.idx)];
        openModal(`Config · ${v.variant_id}`, JSON.stringify(v.config_content || v.parameters || {}, null, 2));
      }));
      vTbody.querySelectorAll('.btn-view-log').forEach(b => b.addEventListener('click', () => {
        const v = variants[Number(b.dataset.idx)];
        const cmd = (v.command || []).join(' ');
        const reasons = (v.failure_reasons || []).length ? `Failure reasons:\n- ${v.failure_reasons.join('\n- ')}\n\n` : '';
        openModal(`Replay Log & Command · ${v.variant_id}`, `${reasons}Command:\n${cmd}\n\n--- replay.log ---\n${v.log_tail || '(Log file not found)'}`);
      }));

      // 4. Dataset Information & Spec Check + Integration Validation Details
      const pre = report.pre_validation;
      if ($('sec-cascade-title')) $('sec-cascade-title').textContent = integrationStageTitle;
      if ($('nav-cascade-btn')) $('nav-cascade-btn').textContent = integrationStageTitle;
      const specBadgeEl = $('spec-status-badge');
      if (specBadgeEl) {
        if (specStatus !== 'NOT_RUN') {
          specBadgeEl.textContent = specStatus;
          specBadgeEl.className = `badge ${statusClass(specStatus)}`;
          specBadgeEl.hidden = false;
        } else {
          specBadgeEl.hidden = true;
        }
      }
      const intBadgeStatus = stagesObj.integration_validation !== undefined
        ? stagesObj.integration_validation
        : (pre ? pre.status : 'NOT_RUN');
      $('preval-status-badge').textContent = intBadgeStatus;
      $('preval-status-badge').className = `badge ${statusClass(intBadgeStatus === 'NOT_RUN' ? '' : intBadgeStatus)}`;
      const datasetInfoEl = $('dataset-info-body');
      const cascadeEl = $('cascade-body');
      const datasetRoot = report.dataset || (pre && pre.dataset) || '';
      const profileName = report.profile || (pre && pre.profile) || '';
      const subParts = [];
      if (report.sample) subParts.push(report.sample);
      if (profileName) subParts.push(profileName);
      if (report.sequence) subParts.push(`seq ${report.sequence}`);
      if (report.scale) subParts.push(report.scale);
      $('dataset-info-sub').textContent = subParts.join(' · ');

      const { seqObj, parameters: pr } = resolveSequenceParameters(pre, report.sequence);
      const lanesRows = seqObj
        ? (seqObj.lanes || []).map(l => `
            <tr>
              <td><code>${esc(l.name)}</code></td>
              <td><code>${esc(l.path)}</code></td>
              <td>${esc(l.frame_count)} (${esc(l.first_frame)}..${esc(l.last_frame)})</td>
              <td><code>${l.dimensions ? `${esc(l.dimensions.width)}×${esc(l.dimensions.height)}` : '—'}</code></td>
              <td><code>${esc((l.channel_layouts || []).map(c => c.join(',')).join(' | '))}</code></td>
            </tr>
          `).join('')
        : '';
      const datasetRootHtml = datasetRoot
        ? `<div class="dataset-root-bar"${lanesRows ? '' : ' style="margin-bottom:0;"'}><span>Dataset Root:</span><code>${esc(datasetRoot)}</code></div>`
        : '';
      const lanesTableHtml = lanesRows
        ? `
          <div class="table-wrap">
            <table class="data-table">
              <thead><tr><th>Lane</th><th>Path</th><th>Frames</th><th>Dimensions</th><th>Channels</th></tr></thead>
              <tbody>${lanesRows}</tbody>
            </table>
          </div>
        `
        : '';
      const specSummaryHtml = buildSpecCheckSummaryHtml(pre, seqObj, specStatus);
      datasetInfoEl.innerHTML = datasetRootHtml || lanesTableHtml || specSummaryHtml
        ? `${datasetRootHtml}${lanesTableHtml}${specSummaryHtml}`
        : '<p style="color:var(--muted);margin:0;">No dataset metadata found in this workspace.</p>';

      if (!seqObj || intBadgeStatus === 'NOT_RUN') {
        cascadeEl.innerHTML = intBadgeStatus === 'NOT_RUN'
          ? '<p style="color:var(--muted);margin:0;">Integration validation was not run in this workspace.</p>'
          : '<p style="color:var(--muted);margin:0;">No pre-replay validation report found in this workspace.</p>';
      } else {
        const dv = seqObj.depth_verification || {};
        const jv = seqObj.jitter_verification || {};
        const hasJv = Boolean(jv.declared_state || jv.observed_pixel_state);
        const jvBadgeClass = hasJv ? statusClass(jv.declared_state === jv.observed_pixel_state ? 'PASS' : 'WARN') : '';
        const vpJv = seqObj.viewproj_jitter_verification || {};
        const ofLanes = (seqObj.optical_flow_verification || {}).lanes || [];

        const valRows = [];

        let dvConfigNote = '—';
        const revZInfo = pr.reverse_z || {};
        const flipInfo = pr.flip_depth || {};
        const revZPart = typeof revZInfo.value === 'boolean' ? `ReverseZ: <code>${esc(revZInfo.value)}</code>` : '';
        const flipPart = `FlipDepth: <code>${esc(flipInfo.value ?? false)}</code>`;
        if (dv.status === 'viewproj_mismatch_flip_resolvable' || flipInfo.value === true) {
          dvConfigNote = [revZPart, 'FlipDepth: <code>true</code>'].filter(Boolean).join(', ');
        } else if (dv.status === 'declaration_mismatch') {
          dvConfigNote = revZPart
            ? `<span class="badge warn">Override</span> ${revZPart}, ${flipPart}`
            : '<span class="badge fail">Fix ReverseZ metadata</span>';
        } else if (dv.status === 'confirmed' || dv.status === 'match' || dv.status === 'visual_qa_confirmed') {
          dvConfigNote = [revZPart, flipPart].filter(Boolean).join(', ');
        }
        if (vpJv.status === 'jittered') {
          dvConfigNote = '<span class="badge fail">Invalid (VP jittered)</span>';
        }
        if (dv.status) {
          const dvBadgeLabel = dv.status === 'visual_qa_confirmed' ? 'confirmed (Visual QA)' : dv.status;
          const dvBadgeCls = dv.status === 'visual_qa_confirmed' ? 'pass' : statusClass(dv.status);
          valRows.push(`
            <tr>
              <td class="val-col-item">Depth &amp; ViewProjection</td>
              <td><span class="badge ${dvBadgeCls}">${esc(dvBadgeLabel || '—')}</span></td>
              <td class="val-col-conclusion">
                Declared ReverseZ: <code>${esc(dv.declared_reverse_z)}</code>
                · Observed Depth: <code>${esc(dv.observed_depth_reverse_z)}</code>
                · ViewProj ReverseZ: <code>${esc(dv.viewproj_reverse_z)}</code>
                (Matches VP: <code>${esc(dv.depth_matches_viewproj)}</code>, Pairs: <code>${esc(dv.sampled_frame_pairs)}</code>${vpJv.status ? `, VP jitter: <code>${esc(vpJv.status)}</code>` : ''})${dv.visual_qa_resolution ? `<div style="margin-top:4px;font-size:12px;color:var(--muted);">Visual QA: ${esc(dv.visual_qa_resolution)}</div>` : ''}
              </td>
              <td class="val-col-config">${dvConfigNote}</td>
            </tr>
          `);
        }

        const mvPrec = seqObj.motion_precision || null;
        if (mvPrec && mvPrec.status) {
          const mpCls = mvPrec.status === 'severe_quantization' ? 'fail' : (mvPrec.status === 'coarse_quantization' ? 'warn' : (mvPrec.status === 'sufficient' ? 'pass' : ''));
          const mpNote = mvPrec.status === 'severe_quantization'
            ? '<span class="badge fail">Upgrade MV precision (R16G16F+)</span>'
            : mvPrec.status === 'coarse_quantization'
              ? '<span class="badge warn">Banding risk</span>'
              : '—';
          valRows.push(`
            <tr>
              <td class="val-col-item">Motion Vector Precision</td>
              <td><span class="badge ${mpCls}">${esc(mvPrec.status)}</span></td>
              <td class="val-col-conclusion">
                Step quantum: <code>${esc(mvPrec.quantum_render_pixels ?? '—')}</code> render px
                · Plateau ratio: <code>${esc(mvPrec.plateau_ratio ?? '—')}</code>
                · Est. effective bits: <code>${esc(mvPrec.estimated_effective_bits ?? '—')}</code>
                · Sampled frames: <code>${esc(mvPrec.sampled_frames ?? 0)}</code>
              </td>
              <td class="val-col-config">${mpNote}</td>
            </tr>
          `);
        }

        const jvAssumedHtml = Array.isArray(jv.assumed_motion_scale_axes) && jv.assumed_motion_scale_axes.length
          ? `<div style="margin-top:3px;">Assumed MVScale axes: <code>${esc(jv.assumed_motion_scale_axes.join(', '))}</code> (multiplier: <code>${esc(jv.motion_scale_multiplier)}</code>)</div>`
          : '';
        const unjitStab = jv.unjitter_stability || null;
        const unjitStabHtml = unjitStab && unjitStab.status
          ? `<div style="margin-top:3px;">Post-unjitter static residual: <code>${esc(unjitStab.status)}</code> (doc <code>[1,1]</code>: <code>${unjitStab.documented_median_step_pixels != null ? Number(unjitStab.documented_median_step_pixels).toFixed(4) + ' px' : '—'}</code>, best <code>${esc(unjitStab.best_scale)}</code>: <code>${unjitStab.best_median_step_pixels != null ? Number(unjitStab.best_median_step_pixels).toFixed(4) + ' px' : '—'}</code>)</div>`
          : '';
        const jvRowCls = (unjitStab && unjitStab.status === 'residual_shake')
          ? 'fail'
          : jvBadgeClass;
        const jvConfigNote = (unjitStab && unjitStab.status === 'residual_shake')
          ? '<span class="badge fail">Residual shake after unjitter</span>'
          : vpJv.status === 'jittered'
            ? '<span class="badge fail">Invalid (VP jittered)</span>'
            : '—';
        if (hasJv) {
          valRows.push(`
            <tr>
              <td class="val-col-item">Jitter Authenticity &amp; Unjitter Stability</td>
              <td><span class="badge ${jvRowCls}">${esc(jv.observed_pixel_state || '—')}</span></td>
              <td class="val-col-conclusion">
                <div>Declared: <code>${esc(jv.declared_state)}</code> · Observed pixel: <code>${esc(jv.observed_pixel_state)}</code></div>
                <div>
                  Median step: <code>${jv.median_step_pixels != null ? Number(jv.median_step_pixels).toFixed(4) + ' px' : '—'}</code>
                  · Sign-flip rate: <code>${esc(jv.sign_flip_rate)}</code>
                  · Pairs: <code>${esc(jv.sampled_frame_pairs)}</code>
                </div>
                ${unjitStabHtml}
                ${jvAssumedHtml}
              </td>
              <td class="val-col-config">${jvConfigNote}</td>
            </tr>
          `);
        }

        const jit = seqObj.jitter || null;
        if (jit && jit.frame_count > 0 && jit.pattern_status != null) {
          const pStatus = String(jit.pattern_status).toLowerCase();
          const targetLen = jit.target_phase_length || 32;
          const { errorReasons, warnReasons } = describeJitterPatternReasons(jit);
          const patCls = pStatus === 'error' ? 'fail' : (pStatus === 'warning' ? 'warn' : (pStatus === 'unjittered' ? '' : 'pass'));
          const patLabel = pStatus === 'error' ? 'error' : (pStatus === 'warning' ? 'warning' : (pStatus === 'unjittered' ? 'unjittered' : 'pass'));
          const rx = jit.range_pixels ? `[${Number(jit.range_pixels.min_x).toFixed(3)}, ${Number(jit.range_pixels.max_x).toFixed(3)}]` : '—';
          const ry = jit.range_pixels ? `[${Number(jit.range_pixels.min_y).toFixed(3)}, ${Number(jit.range_pixels.max_y).toFixed(3)}]` : '—';
          const sx = jit.span_pixels ? Number(jit.span_pixels.x).toFixed(3) : '—';
          const sy = jit.span_pixels ? Number(jit.span_pixels.y).toFixed(3) : '—';
          const patNote = pStatus === 'error'
            ? `<div style="display:flex;flex-wrap:wrap;gap:4px;">${(errorReasons.length ? errorReasons : ['Invalid jitter pattern']).map(r => `<span class="badge fail">${esc(r)}</span>`).join('')}</div>`
            : pStatus === 'warning'
              ? `<div style="display:flex;flex-wrap:wrap;gap:4px;">${(warnReasons.length ? warnReasons : [`< ${targetLen} samples (${jit.unique_count})`]).map(r => `<span class="badge warn">${esc(r)}</span>`).join('')}</div>`
              : `<span class="badge pass">≥ ${esc(targetLen)} samples</span>`;
          valRows.push(`
            <tr>
              <td class="val-col-item">Jitter Sample Pattern</td>
              <td><span class="badge ${patCls}">${esc(patLabel)}</span></td>
              <td class="val-col-conclusion">
                <div>Phase length: <code>${esc(jit.phase_length)}</code> · Unique samples: <code>${esc(jit.unique_count)}</code> (target ≥ <code>${esc(targetLen)}</code>) · Quadrants: <code>${esc(jit.quadrants)}/4</code></div>
                <div>Range X: <code>${esc(rx)}</code> px (span <code>${esc(sx)}</code>) · Range Y: <code>${esc(ry)}</code> px (span <code>${esc(sy)}</code>) · Min spacing: <code>${jit.minimum_spacing_pixels != null ? Number(jit.minimum_spacing_pixels).toFixed(4) + ' px' : '—'}</code></div>
              </td>
              <td class="val-col-config">${patNote}</td>
            </tr>
          `);
        }

        const nssDiagObj = seqObj.nss_diagnostics || null;
        const nssHistAgg = ((nssDiagObj || {}).aggregate || {}).histogram || null;
        const nssHistInterp = ((nssDiagObj || {}).interpretation || {}).histogram || null;
        if (nssHistAgg && nssHistInterp) {
          const hCls = nssHistInterp.assessment === 'input_value_anomalies_detected' ? 'warn' : 'pass';
          const hLabel = nssHistInterp.assessment === 'input_value_anomalies_detected' ? 'warning' : 'pass';
          const expMeta = seqObj.exposure || {};
          const expMin = expMeta.minimum != null ? Number(expMeta.minimum).toPrecision(4) : '—';
          const expMax = expMeta.maximum != null ? Number(expMeta.maximum).toPrecision(4) : '—';
          const expRangeStr = expMin === expMax ? `<code>${esc(expMin)}</code>` : `<code>[${esc(expMin)}, ${esc(expMax)}]</code>`;
          const darkPct = nssHistAgg.dark_fraction != null ? `${(Number(nssHistAgg.dark_fraction) * 100).toFixed(1)}%` : '—';
          const brightPct = nssHistAgg.bright_fraction != null ? `${(Number(nssHistAgg.bright_fraction) * 100).toFixed(1)}%` : '—';
          valRows.push(`
            <tr>
              <td class="val-col-item">Exposure &amp; Luminance Histogram</td>
              <td><span class="badge ${hCls}">${esc(hLabel)}</span></td>
              <td class="val-col-conclusion">
                Exposure: ${expRangeStr} · Dark (&lt;0.1): <code>${esc(darkPct)}</code> · Bright (&gt;0.9): <code>${esc(brightPct)}</code> · Non-finite: <code>${esc(nssHistAgg.non_finite_pixels ?? 0)}</code> · Negative: <code>${esc(nssHistAgg.negative_input_pixels ?? 0)}</code>
              </td>
              <td class="val-col-config">—</td>
            </tr>
          `);
        }

        const ofResolvedCheck = ((report.visual_qa && Array.isArray(report.visual_qa.resolved_checks))
          ? report.visual_qa.resolved_checks.find(rc => rc && rc.check_id === 'optical_flow.older_pair_better')
          : null);
        const ofResolvedFinding = ((pre && Array.isArray(pre.findings))
          ? pre.findings.find(f => f && f.check_id === 'optical_flow.older_pair_better' && f.resolved_by_visual_qa)
          : null);
        const ofVqaResolution = (ofResolvedCheck && ofResolvedCheck.resolution)
          || (ofResolvedFinding && String(ofResolvedFinding.message || '').replace(/^\[Resolved by Visual QA\]\s*/i, ''))
          || '';

        ofLanes.forEach(lane => {
          const warnList = collectOpticalFlowWarnFrames(lane);
          const compared = lane.compared_frames ?? 0;
          const total = lane.frame_count ?? 0;
          let ofStatusLabel = 'not_compared';
          let ofStatusCls = '';
          let ofConclusion = `<code>${esc(lane.name)}</code>: <code>0/${esc(total)}</code> frames compared`;
          if (warnList.length > 0 && ofVqaResolution) {
            ofStatusLabel = 'resolved (Visual QA)';
            ofStatusCls = 'pass';
            ofConclusion = `<code>${esc(lane.name)}</code>: <strong>${warnList.length}</strong>/${esc(compared)} compared frame(s) had TP1/TM3 &gt; TP1/TM1 (frames: <code>${esc(warnList.join(', '))}</code>)<div style="margin-top:4px;font-size:12px;color:var(--muted);">Visual QA: ${esc(ofVqaResolution)}</div>`;
          } else if (warnList.length > 0) {
            ofStatusLabel = `warning (${warnList.length})`;
            ofStatusCls = 'warn';
            ofConclusion = `<code>${esc(lane.name)}</code>: <strong>${warnList.length}</strong>/${esc(compared)} compared frame(s) favor TP1/TM3 over TP1/TM1 (frames: <code>${esc(warnList.join(', '))}</code>)`;
          } else if (compared > 0) {
            ofStatusLabel = 'normal';
            ofStatusCls = 'pass';
            ofConclusion = `<code>${esc(lane.name)}</code>: All <code>${esc(compared)}/${esc(total)}</code> frames pair normally (TP1/TM1 PSNR ≥ TP1/TM3 · 0 abnormal pairs)`;
          }
          valRows.push(`
            <tr>
              <td class="val-col-item">Optical Flow Pairing</td>
              <td><span class="badge ${ofStatusCls}">${esc(ofStatusLabel)}</span></td>
              <td class="val-col-conclusion">${ofConclusion}</td>
              <td class="val-col-config">—</td>
            </tr>
          `);
        });

        const paramKeys = [
          ['motion_vector_scale', 'MotionVectorScale'],
          ['reverse_z', 'ReverseZ'],
          ['flip_depth', 'FlipDepth'],
          ['transpose_view_projection', 'TransposeViewProjectionOnLoad'],
          ['jitter_scale', 'JitterScale'],
          ['motion_vectors_jitter_cancellation', 'MotionVectorsJitterCancellation'],
          ['tonemap', 'Tonemap']
        ];
        paramKeys.forEach(([k, title]) => {
          if ((k === 'tonemap' || k === 'reverse_z') && !(k in pr)) return;
          const info = pr[k] || {};
          const cands = Array.isArray(info.candidates) ? info.candidates : [];
          const isNotApplicable = (k === 'transpose_view_projection' || k === 'tonemap') && info.value === null && (!cands.length || (cands.length === 1 && cands[0] === null));
          const badgeHtml = isNotApplicable
            ? '<span class="badge">n/a</span>'
            : `<span class="badge ${statusClass(info.status)}">${esc(info.status || 'n/a')}</span>`;
          let axesNote = '';
          if (info.confirmed_axes && typeof info.confirmed_axes === 'object') {
            axesNote = ` · Axes: <code>x=${info.confirmed_axes.x ? 'confirmed' : 'unresolved'}</code>, <code>y=${info.confirmed_axes.y ? 'confirmed' : 'unresolved'}</code>`;
          }
          const effScaleNote = k === 'motion_vector_scale' && Array.isArray(info.recommended_motion_vector_scale)
            ? ` · Effective pixel scale: <code>${esc(info.recommended_motion_vector_scale)}</code>`
            : '';
          const conclusionHtml = isNotApplicable
            ? `${esc(info.reason || 'Not applicable for this sample.')}`
            : `Recommended multiplier: <code>${esc(info.value)}</code>${effScaleNote}${axesNote}${info.reason ? ` · Reason: ${esc(info.reason)}` : ''}`;
          let configHtml = '—';
          if (!isNotApplicable) {
            if (cands.length > 1) {
              configHtml = `<span class="badge accent">Sweep ×${cands.length}</span> ${cands.map(c => `<code>${esc(c)}</code>`).join(', ')}`;
            } else if (cands.length === 1) {
              configHtml = `<span class="badge pass">Locked</span> <code>${esc(cands[0])}</code>`;
            } else if (info.value !== undefined) {
              configHtml = `<code>${esc(info.value)}</code>`;
            }
          }
          valRows.push(`
            <tr>
              <td class="val-col-item"><code>${esc(title)}</code></td>
              <td>${badgeHtml}</td>
              <td class="val-col-conclusion">${conclusionHtml}</td>
              <td class="val-col-config">${configHtml}</td>
            </tr>
          `);
        });

        const depthPreviewHtml = renderDepthPreviewsDetails(dv);
        const jitterPlotHtml = renderJitterPatternDetails(seqObj.jitter);
        const ofDetailsHtml = renderOpticalFlowDetails(ofLanes, ofVqaResolution);
        const nssDiagHtml = renderNssDiagnosticsDetails(seqObj.nss_diagnostics, seqObj.jitter_verification);
        const validationConclusionHtml = buildIntegrationSummaryHtml(pre, seqObj, pr, integrationStageTitle, intBadgeStatus);

        cascadeEl.innerHTML = `
          ${validationConclusionHtml}
          <div class="table-wrap">
            <table class="data-table val-table">
              <thead>
                <tr>
                  <th>Validation Item</th>
                  <th>Status</th>
                  <th>Conclusion</th>
                  <th>Candidates</th>
                </tr>
              </thead>
              <tbody>
                ${valRows.join('')}
              </tbody>
            </table>
          </div>
          ${depthPreviewHtml}
          ${jitterPlotHtml}
          ${ofDetailsHtml}
          ${nssDiagHtml}
        `;
        const jitVidList = (((((seqObj.nss_diagnostics || {}).aggregate || {}).jitter || {}).videos) || [])
          .filter(v => v && safeRelMp4Src(v.artifact));
        const jitSelA = $('jit-select-a'), jitSelB = $('jit-select-b');
        if (jitVidList.length > 0 && jitSelA && jitSelB) {
          const jitVidA = $('jit-video-a'), jitVidB = $('jit-video-b');
          const allJitVids = () => [jitVidA, jitVidB].filter(Boolean);
          let jitSplitPct = 50, jitZoom = 1, jitPanX = 0, jitPanY = 0;
          let jitSyncTicket = 0;
          let jitIsPlaying = false;
          const syncJitPlayBtnLabel = () => {
            if ($('jit-btn-play')) $('jit-btn-play').textContent = jitIsPlaying ? '⏸ Pause' : '▶ Play Sync';
          };

          const jitCanvasCtrl = createDualVideoCanvasController({
            wipeViewportEl: $('jit-wipe-viewport'),
            wipeCanvasEl: $('jit-wipe-canvas'),
            sbsViewportEl: $('jit-sbs-viewport'),
            sbsCanvasAEl: $('jit-sbs-canvas-a'),
            sbsCanvasBEl: $('jit-sbs-canvas-b'),
            videoAEl: jitVidA,
            videoBEl: jitVidB,
            getState: () => ({ splitPct: jitSplitPct, zoom: jitZoom, panX: jitPanX, panY: jitPanY }),
          });

          const seqJitAgg = ((((seqObj.nss_diagnostics || {}).aggregate || {}).jitter) || {});
          const renderJitSlotMeta = v => {
            if (!v) return '';
            const safeMp4 = safeRelMp4Src(v.artifact);
            const disp = resolveJitVideoDisplay(v, seqObj.jitter_verification, seqJitAgg);
            return `${disp.badgeHtml} <span class="slot-video-meta"><code>${esc(v.width)}×${esc(v.height)}</code> · <code>${esc(v.frame_count)}</code> frames @ <code>${esc(v.fps)}</code> fps · <a href="${esc(safeMp4)}" target="_blank" rel="noopener noreferrer">Open MP4</a></span>`;
          };

          const updateJitPairSelection = async () => {
            const ticket = ++jitSyncTicket;
            const vA = jitVidList.find(v => v.variant_id === jitSelA.value) || jitVidList[0];
            const vB = jitVidList.find(v => v.variant_id === jitSelB.value) || jitVidList[Math.min(1, jitVidList.length - 1)];
            const dispA = resolveJitVideoDisplay(vA, seqObj.jitter_verification, seqJitAgg);
            const dispB = resolveJitVideoDisplay(vB, seqObj.jitter_verification, seqJitAgg);
            const shouldPlay = jitIsPlaying || Boolean((jitVidA && !jitVidA.paused) || (jitVidB && !jitVidB.paused));
            jitIsPlaying = shouldPlay;
            syncJitPlayBtnLabel();
            const rawTime = (jitVidA && Number.isFinite(jitVidA.currentTime)) ? jitVidA.currentTime : 0;
            const refTime = rawTime < 0.002 ? 0 : rawTime;
            const rate = Number(($('jit-select-speed') || {}).value) || 1;
            allJitVids().forEach(el => el.pause());
            if ($('jit-params-a')) $('jit-params-a').innerHTML = renderJitSlotMeta(vA);
            if ($('jit-params-b')) $('jit-params-b').innerHTML = renderJitSlotMeta(vB);
            if ($('jit-wipe-label-a')) $('jit-wipe-label-a').textContent = `A · ${dispA.label || vA.variant_id}`;
            if ($('jit-wipe-label-b')) $('jit-wipe-label-b').textContent = `B · ${dispB.label || vB.variant_id}`;
            if ($('jit-sbs-label-a')) $('jit-sbs-label-a').textContent = `A · ${dispA.label || vA.variant_id}`;
            if ($('jit-sbs-label-b')) $('jit-sbs-label-b').textContent = `B · ${dispB.label || vB.variant_id}`;
            const srcA = safeRelMp4Src(vA.artifact) || '';
            const srcB = safeRelMp4Src(vB.artifact) || '';
            if (jitVidA && jitVidA.getAttribute('src') !== srcA) {
              jitVidA.setAttribute('src', srcA);
              jitVidA.load();
            }
            if (jitVidB && jitVidB.getAttribute('src') !== srcB) {
              jitVidB.setAttribute('src', srcB);
              jitVidB.load();
            }
            await Promise.all(allJitVids().map(waitVideoReady));
            if (ticket !== jitSyncTicket) return;
            await Promise.all(allJitVids().map(el => {
              el.playbackRate = rate;
              return waitVideoSeeked(el, refTime, true);
            }));
            if (ticket !== jitSyncTicket) return;
            jitCanvasCtrl.scheduleDraw();
            if (jitIsPlaying) {
              const activeVids = allJitVids().filter(el => el.getAttribute('src'));
              const results = await Promise.all(activeVids.map(el => el.play().then(() => true).catch(() => false)));
              if (ticket !== jitSyncTicket) return;
              if (activeVids.length === 0 || results.every(ok => !ok)) {
                jitIsPlaying = false;
              } else {
                jitCanvasCtrl.ensureLoop();
              }
            }
            syncJitPlayBtnLabel();
          };

          jitSelA.value = jitVidList[0].variant_id;
          const docVid = jitVidList.find(v => v.variant_id === 'documented_1_1') || jitVidList[Math.min(1, jitVidList.length - 1)];
          jitSelB.value = docVid.variant_id;
          updateJitPairSelection();

          jitSelA.addEventListener('change', updateJitPairSelection);
          jitSelB.addEventListener('change', updateJitPairSelection);
          if ($('jit-btn-swap-ab')) {
            $('jit-btn-swap-ab').addEventListener('click', () => {
              const tmp = jitSelA.value;
              jitSelA.value = jitSelB.value;
              jitSelB.value = tmp;
              updateJitPairSelection();
            });
          }

          const updateJitSplit = (pct, preserveBlinkLabel = false) => {
            jitSplitPct = Math.max(0, Math.min(100, Number(pct)));
            if ($('jit-wipe-split-range')) $('jit-wipe-split-range').value = String(jitSplitPct);
            if ($('jit-wipe-split-label')) $('jit-wipe-split-label').textContent = `${jitSplitPct.toFixed(0)}%`;
            if ($('jit-wipe-divider')) $('jit-wipe-divider').style.left = `${jitSplitPct}%`;
            if (!preserveBlinkLabel && $('jit-btn-blink-ab')) {
              $('jit-btn-blink-ab').textContent = 'Blink A ↔ B';
            }
            jitCanvasCtrl.scheduleDraw();
          };
          if ($('jit-wipe-split-range')) {
            $('jit-wipe-split-range').addEventListener('input', e => updateJitSplit(e.target.value));
          }
          if ($('jit-btn-split-50')) {
            $('jit-btn-split-50').addEventListener('click', () => updateJitSplit(50));
          }

          const applyJitTransform = () => {
            if ($('jit-wipe-zoom-label')) $('jit-wipe-zoom-label').textContent = `${Math.round(jitZoom * 100)}%`;
            if ($('jit-wipe-zoom-range')) $('jit-wipe-zoom-range').value = String(Math.round(jitZoom * 100));
            jitCanvasCtrl.scheduleDraw();
          };
          const setJitZoomAroundPoint = (nextZoom, cx, cy) => {
            const clamped = Math.max(0.5, Math.min(8, nextZoom));
            jitPanX = cx - (cx - jitPanX) * (clamped / jitZoom);
            jitPanY = cy - (cy - jitPanY) * (clamped / jitZoom);
            jitZoom = clamped;
            if (Math.abs(jitZoom - 1) < 0.01) { jitZoom = 1; jitPanX = 0; jitPanY = 0; }
            applyJitTransform();
          };
          const jitVp = $('jit-wipe-viewport');
          const jitDiv = $('jit-wipe-divider');
          let draggingJitDiv = false, draggingJitPan = false, jitStartX = 0, jitStartY = 0;
          if (jitDiv) {
            jitDiv.addEventListener('pointerdown', e => {
              e.stopPropagation();
              draggingJitDiv = true;
              jitDiv.setPointerCapture(e.pointerId);
            });
          }
          if (jitVp) {
            jitVp.addEventListener('pointerdown', e => {
              if (jitDiv && (e.target === jitDiv || jitDiv.contains(e.target))) return;
              draggingJitPan = true;
              jitStartX = e.clientX - jitPanX;
              jitStartY = e.clientY - jitPanY;
              jitVp.classList.add('panning');
              jitVp.setPointerCapture(e.pointerId);
            });
            jitVp.addEventListener('wheel', e => {
              if (!(e.ctrlKey || e.metaKey)) return;
              e.preventDefault();
              const rect = jitVp.getBoundingClientRect();
              setJitZoomAroundPoint(jitZoom * Math.exp(-e.deltaY * 0.0018), e.clientX - rect.left, e.clientY - rect.top);
            }, { passive: false });
          }
          window.addEventListener('pointermove', e => {
            if (draggingJitDiv && jitVp) {
              const rect = jitVp.getBoundingClientRect();
              if (rect.width > 0) updateJitSplit(((e.clientX - rect.left) / rect.width) * 100);
            } else if (draggingJitPan) {
              jitPanX = e.clientX - jitStartX;
              jitPanY = e.clientY - jitStartY;
              applyJitTransform();
            }
          });
          window.addEventListener('pointerup', () => {
            draggingJitDiv = false;
            draggingJitPan = false;
            if (jitVp) jitVp.classList.remove('panning');
          });
          if ($('jit-wipe-zoom-range') && jitVp) {
            $('jit-wipe-zoom-range').addEventListener('input', e => {
              const rect = jitVp.getBoundingClientRect();
              setJitZoomAroundPoint(Number(e.target.value) / 100, rect.width / 2, rect.height / 2);
            });
          }
          if ($('jit-btn-reset-zoom')) {
            $('jit-btn-reset-zoom').addEventListener('click', () => {
              jitZoom = 1; jitPanX = 0; jitPanY = 0;
              applyJitTransform();
            });
          }
          if ($('jit-btn-blink-ab')) {
            $('jit-btn-blink-ab').addEventListener('click', () => {
              if (jitSplitPct >= 99) {
                updateJitSplit(0, true);
                $('jit-btn-blink-ab').textContent = 'Blink: Showing B (Click → A)';
              } else {
                updateJitSplit(100, true);
                $('jit-btn-blink-ab').textContent = 'Blink: Showing A (Click → B)';
              }
            });
          }
          const parentDetails = jitSelA.closest('details');
          if (parentDetails) {
            parentDetails.addEventListener('toggle', () => {
              if (parentDetails.open) {
                jitCanvasCtrl.scheduleDraw();
              }
            });
          }
          if ($('jit-select-layout')) {
            $('jit-select-layout').addEventListener('change', () => {
              const isWipe = $('jit-select-layout').value === 'wipe';
              if (jitVp) jitVp.hidden = !isWipe;
              if ($('jit-wipe-slider-ctl')) $('jit-wipe-slider-ctl').hidden = !isWipe;
              if ($('jit-btn-blink-ab')) $('jit-btn-blink-ab').hidden = !isWipe;
              if ($('jit-sbs-viewport')) $('jit-sbs-viewport').hidden = isWipe;
              jitCanvasCtrl.scheduleDraw();
            });
          }
          if ($('jit-btn-play')) {
            $('jit-btn-play').addEventListener('click', async () => {
              if (!jitVidA) return;
              const rate = Number(($('jit-select-speed') || {}).value) || 1;
              const actuallyPlaying = jitIsPlaying && Boolean((jitVidA && !jitVidA.paused) || (jitVidB && !jitVidB.paused));
              if (!actuallyPlaying) {
                jitIsPlaying = true;
                syncJitPlayBtnLabel();
                const refTime = jitVidA.currentTime || 0;
                await Promise.all(allJitVids().map(v => {
                  v.playbackRate = rate;
                  return waitVideoSeeked(v, refTime, true);
                }));
                if (!jitIsPlaying) return;
                const activeVids = allJitVids().filter(v => v.getAttribute('src'));
                const results = await Promise.all(activeVids.map(v => v.play().then(() => true).catch(() => false)));
                if (activeVids.length === 0 || results.every(ok => !ok)) {
                  jitIsPlaying = false;
                } else {
                  jitCanvasCtrl.ensureLoop();
                }
                syncJitPlayBtnLabel();
              } else {
                jitIsPlaying = false;
                syncJitPlayBtnLabel();
                allJitVids().forEach(v => v.pause());
                const refTime = jitVidA.currentTime || 0;
                if (jitVidB) await waitVideoSeeked(jitVidB, refTime, true);
                jitCanvasCtrl.scheduleDraw();
              }
            });
          }
          if ($('jit-select-speed')) {
            $('jit-select-speed').addEventListener('change', () => {
              const rate = Number($('jit-select-speed').value) || 1;
              allJitVids().forEach(v => { v.playbackRate = rate; });
            });
          }
          if (jitVidA && jitVidB) {
            jitVidA.addEventListener('timeupdate', () => {
              if (!jitVidA.paused && Math.abs(jitVidB.currentTime - jitVidA.currentTime) > 0.03) {
                try { jitVidB.currentTime = jitVidA.currentTime; } catch (_) {}
              }
            });
          }
        }
      }

      // 5. Findings List (group identical findings across frames into a single card listing frame numbers)
      const allFindings = [];
      if (pre && Array.isArray(pre.findings)) {
        pre.findings.forEach(f => {
          const fStage = isSpecCheckFindingId(f.check_id) ? 'Dataset Spec Check' : integrationStageTitle;
          allFindings.push({ stage: fStage, ...f });
        });
      }
      if (pre && Array.isArray(pre.sequences)) {
        pre.sequences.forEach(s => {
          const dWarn = ((s || {}).nss_diagnostics || {}).warnings;
          if (Array.isArray(dWarn)) {
            dWarn.forEach(w => allFindings.push({
              stage: integrationStageTitle,
              severity: 'warning',
              check_id: w.code || 'nss.diagnostic.warning',
              sequence: s.sequence || '0000',
              frame: w.frame !== undefined ? w.frame : null,
              path: '',
              message: w.message || '',
              remediation: 'Inspect the NSS Offline Pixel Diagnostics section in Dataset Validation.'
            }));
          }
        });
      }
      if (report.post_validation) {
        if (Array.isArray(report.post_validation.variants)) {
          report.post_validation.variants.forEach(v => {
            (v.findings || []).forEach(f => allFindings.push({ stage: `Dataset Replay (${v.variant_id})`, ...f }));
          });
        }
        if (Array.isArray(report.post_validation.findings)) {
          report.post_validation.findings.forEach(f => allFindings.push({ stage: 'Dataset Replay', ...f }));
        }
      }

      function formatFindingExpected(g, observedPayload) {
        if (String(g.check_id || '').endsWith('.frame_alignment') && Array.isArray(observedPayload)) {
          const info = computeAlignmentMismatch(observedPayload, g.expected);
          if (info && info.best) {
            const expParts = info.candidates.map(([k, arr]) =>
              k === 'expected' ? summarizeFrameArray(arr) : `${k}: ${summarizeFrameArray(arr)}`
            );
            const diffParts = [`observed ${summarizeFrameArray(observedPayload)}`];
            if (info.best.missing.length) {
              diffParts.push(`missing ${summarizeFrameArray(info.best.missing)}`);
            }
            if (info.best.extra.length) {
              diffParts.push(`unexpected ${summarizeFrameArray(info.best.extra)}`);
            }
            return `${expParts.join(' | ')} — ${diffParts.join(', ')}`;
          }
        }
        return g.expected;
      }

      function groupFindings(items) {
        const map = new Map();
        items.forEach(f => {
          const loc = normalizeFindingLocation(f);
          const key = JSON.stringify([
            f.stage || '',
            String(f.severity || '').toLowerCase(),
            f.check_id || '',
            f.sequence || '',
            loc,
            f.message || '',
            f.expected !== undefined ? f.expected : null,
            f.remediation || ''
          ]);
          let group = map.get(key);
          if (!group) {
            group = {
              stage: f.stage,
              severity: f.severity,
              check_id: f.check_id,
              sequence: f.sequence,
              loc,
              message: f.message,
              expected: f.expected,
              remediation: f.remediation,
              frames: [],
              frameSet: new Set(),
              occurrences: 0,
              observedEntries: []
            };
            map.set(key, group);
          }
          group.occurrences += 1;
          if (String(f.check_id || '').endsWith('.frame_alignment') && Array.isArray(f.observed)) {
            const info = computeAlignmentMismatch(f.observed, f.expected);
            if (info && info.best) {
              info.best.missing.concat(info.best.extra).forEach(af => {
                if (!group.frameSet.has(af)) {
                  group.frameSet.add(af);
                  group.frames.push(af);
                }
              });
            }
          }
          if (f.frame !== null && f.frame !== undefined && !group.frameSet.has(f.frame)) {
            group.frameSet.add(f.frame);
            group.frames.push(f.frame);
          }
          if (f.observed !== undefined) {
            group.observedEntries.push({
              frame: f.frame !== undefined ? f.frame : null,
              path: f.path || null,
              observed: f.observed
            });
          }
        });
        const grouped = Array.from(map.values());
        grouped.forEach(g => {
          g.frames.sort((a, b) => (Number(a) - Number(b)) || String(a).localeCompare(String(b)));
        });
        return grouped;
      }

      const groupedAllFindings = groupFindings(allFindings);
      $('findings-count-badge').textContent = groupedAllFindings.length !== allFindings.length
        ? `${groupedAllFindings.length} group(s) (${allFindings.length} total)`
        : `${allFindings.length} finding(s)`;

      function renderFindings(filterSev) {
        const listEl = $('findings-list');
        const filtered = filterSev === 'all'
          ? groupedAllFindings
          : groupedAllFindings.filter(g => String(g.severity || '').toLowerCase() === filterSev);
        if (!filtered.length) {
          listEl.innerHTML = '<p style="color:var(--muted);margin:0;">No findings for the selected filter.</p>';
          return;
        }
        listEl.innerHTML = filtered.map(g => {
          const singleFrameSuffix = g.frames.length === 1 ? `:${esc(g.frames[0])}` : '';
          let observedPayload = undefined;
          if (g.observedEntries.length === 1) {
            observedPayload = g.observedEntries[0].observed;
          } else if (g.observedEntries.length > 1) {
            const distinctObs = new Set(g.observedEntries.map(e => JSON.stringify(e.observed)));
            observedPayload = distinctObs.size === 1
              ? g.observedEntries[0].observed
              : g.observedEntries.map(e => (e.frame != null ? { frame: e.frame, observed: e.observed } : e.observed));
          }
          return `
            <div class="finding-item ${esc(String(g.severity || '').toLowerCase())}">
              <div class="finding-head">
                <span class="badge ${statusClass(g.severity)}">${esc(String(g.severity || '').toUpperCase())}</span>
                <span class="badge">${esc(g.stage)}</span>
                <code>${esc(g.check_id)}</code>
                ${g.loc ? `<span style="color:var(--muted);font-size:12px;">(${esc(g.loc)}${singleFrameSuffix})</span>` : ''}
                ${g.frames.length > 1 ? `<span class="badge ${statusClass(g.severity)}">${g.frames.length} frames</span>` : ''}
              </div>
              <div style="font-weight:550;margin-bottom:6px;">${esc(g.message)}</div>
              <div class="finding-details">
                ${g.frames.length > 0 ? `<div><strong>Frames (${g.frames.length}):</strong> <code>${esc(g.frames.join(', '))}</code></div>` : ''}
                ${g.expected !== undefined && g.expected !== null && g.expected !== '' ? `<div><strong>Expected:</strong> <code>${esc(formatFindingExpected(g, observedPayload))}</code></div>` : ''}
                ${g.remediation ? `<div><strong>Remediation:</strong> ${esc(g.remediation)}</div>` : ''}
              </div>
              ${observedPayload !== undefined ? `
                <details class="raw-observed">
                  <summary>View Observed Evidence JSON${g.observedEntries.length > 1 ? ` (${g.observedEntries.length} occurrences)` : ''}</summary>
                  <pre>${esc(JSON.stringify(observedPayload, null, 2))}</pre>
                </details>
              ` : ''}
            </div>
          `;
        }).join('');
      }
      renderFindings('all');
      document.querySelectorAll('#finding-filters button').forEach(btn => {
        btn.addEventListener('click', () => {
          document.querySelectorAll('#finding-filters button').forEach(b => b.classList.remove('active'));
          btn.classList.add('active');
          renderFindings(btn.dataset.sev);
        });
      });

      // Render optional Visual QA & Recommendations section when reports/visual-qa.json is present
      const vqa = report.visual_qa;
      const vqaSec = $('sec-visual-qa');
      const vqaNav = $('nav-visual-qa-btn');
      const findingsBody = $('findings-card-body');
      const findingsFilters = $('finding-filters');
      const findingsToggle = $('btn-toggle-findings');
      const setFindingsCollapsed = (collapsed) => {
        if (findingsBody) findingsBody.hidden = collapsed;
        if (findingsFilters) findingsFilters.hidden = collapsed;
        if (findingsToggle) {
          findingsToggle.textContent = collapsed ? 'Expand Raw Findings' : 'Collapse';
          findingsToggle.setAttribute('aria-expanded', collapsed ? 'false' : 'true');
        }
      };
      if (findingsToggle) {
        findingsToggle.onclick = () => setFindingsCollapsed(!findingsBody.hidden);
      }

      if (vqa && typeof vqa === 'object') {
        vqaSec.hidden = false;
        if (vqaNav) vqaNav.hidden = false;
        setFindingsCollapsed(true);
        const stagesText = Array.isArray(vqa.stages_reviewed) ? vqa.stages_reviewed.join(' + ') : '';
        $('visual-qa-meta').textContent = [vqa.mode || 'multi-persona', stagesText ? `stages: ${stagesText}` : ''].filter(Boolean).join(' · ');

        const blocks = [];

        const formatRationaleHtml = (recObj) => {
          const highlightParams = (text) => esc(text).replace(
            /\b(ReverseZ|FlipDepth|MotionVectorScale|JitterScale|MotionVectorsJitterCancellation|TransposeViewProjectionOnLoad|Exposure)\b/g,
            '<code>$1</code>'
          );
          if (Array.isArray(recObj.rationale_items) && recObj.rationale_items.length > 0) {
            const summaryLine = recObj.summary ? `<div style="font-size:13px;margin-bottom:8px;">${highlightParams(String(recObj.summary))}</div>` : '';
            const lis = recObj.rationale_items.map(item => {
              if (item && typeof item === 'object') {
                const param = item.parameter ? `<code>${esc(item.parameter)}${item.value !== undefined ? `=${esc(JSON.stringify(item.value))}` : ''}</code> ` : '';
                return `<li style="margin:4px 0;line-height:1.55;">${param}${highlightParams(String(item.reason || ''))}</li>`;
              }
              return `<li style="margin:4px 0;line-height:1.55;">${highlightParams(String(item || ''))}</li>`;
            }).join('');
            return `${summaryLine}<ul style="margin:4px 0 0 18px;padding:0;font-size:13px;color:var(--muted);">${lis}</ul>`;
          }
          const raw = String(recObj.rationale || '').trim();
          if (!raw) return '';
          // Auto-split dense "(1) ...; (2) ..." or newline-separated rationale into scannable bullets
          const numberedRe = /(?:^|[\s;:])\(\d+\)\s+/;
          if (numberedRe.test(raw)) {
            const parts = raw.split(/\s*;?\s*\(\d+\)\s+/).map(s => s.trim().replace(/[;.\s]+$/, '')).filter(Boolean);
            const lead = !/^\(\d+\)/.test(raw) && parts.length > 1 ? parts.shift().replace(/:$/, '') : '';
            const leadHtml = lead ? `<div style="font-size:13px;margin-bottom:6px;">${highlightParams(lead)}</div>` : '';
            const lis = parts.map(p => `<li style="margin:4px 0;line-height:1.55;">${highlightParams(p)}.</li>`).join('');
            return `${leadHtml}<ul style="margin:4px 0 0 18px;padding:0;font-size:13px;color:var(--muted);">${lis}</ul>`;
          }
          const lines = raw.split(/\n+/).map(s => s.replace(/^[-*•]\s*/, '').trim()).filter(Boolean);
          if (lines.length > 1) {
            const lis = lines.map(l => `<li style="margin:4px 0;line-height:1.55;">${highlightParams(l)}</li>`).join('');
            return `<ul style="margin:4px 0 0 18px;padding:0;font-size:13px;color:var(--muted);">${lis}</ul>`;
          }
          return `<div style="font-size:13px;line-height:1.55;color:var(--muted);">${highlightParams(raw)}</div>`;
        };

        const rec = vqa.narrowed_config_recommendation;
        if (rec && typeof rec === 'object') {
          const overrides = rec.locked_overrides && typeof rec.locked_overrides === 'object'
            ? Object.entries(rec.locked_overrides).map(([k, v]) => `<code class="badge" style="margin-right:6px;">${esc(k)}=${esc(JSON.stringify(v))}</code>`).join('')
            : '';
          blocks.push(`
            <div class="val-conclusion-box info" style="margin-bottom:14px;">
              <div style="font-weight:650;margin-bottom:8px;">Narrowed Configuration Recommendation${rec.selected_variant ? ` · Selected: <code>${esc(rec.selected_variant)}</code>` : ''}${rec.total_variants_evaluated ? ` (${esc(String(rec.total_variants_evaluated))} variants evaluated)` : ''}</div>
              ${overrides ? `<div style="display:flex;flex-wrap:wrap;gap:6px;margin-bottom:10px;">${overrides}</div>` : ''}
              ${formatRationaleHtml(rec)}
            </div>
          `);
        }

        const vqaFindings = Array.isArray(vqa.verified_findings) ? vqa.verified_findings : [];
        if (vqaFindings.length > 0) {
          blocks.push('<div class="finding-list">' + vqaFindings.map(f => {
            const prio = String(f.priority || 'P2').toUpperCase();
            const sevCls = prio === 'P0' ? 'error' : prio === 'P1' ? 'warning' : 'info';
            const framesStr = Array.isArray(f.frames) && f.frames.length ? `Frames: ${f.frames.join(', ')}` : '';
            const imgsHtml = Array.isArray(f.evidence_images) && f.evidence_images.length
              ? `<div style="display:flex;flex-wrap:wrap;gap:10px;margin-top:8px;">` + f.evidence_images.map(src =>
                  `<a class="vqa-evidence-figure" href="${esc(src)}" target="_blank" rel="noopener">
                     <img src="${esc(src)}" alt="${esc(src)}">
                     <div class="vqa-evidence-caption">${esc(src)}</div>
                   </a>`
                ).join('') + `</div>`
              : '';
            return `
              <div class="finding-item ${sevCls}">
                <div class="finding-head">
                  <span class="badge ${prio === 'P0' ? 'fail' : prio === 'P1' ? 'warn' : ''}">${esc(prio)}</span>
                  <strong>${esc(f.title || 'Finding')}</strong>
                  ${f.stage ? `<span class="badge">${esc(f.stage)}</span>` : ''}
                  ${f.pillar ? `<span class="badge">${esc(f.pillar)}</span>` : ''}
                  ${f.category ? `<code class="badge">${esc(f.category)}</code>` : ''}
                  ${framesStr ? `<span style="font-size:12px;color:var(--muted);">${esc(framesStr)}</span>` : ''}
                </div>
                ${f.root_cause ? `<div style="margin-top:6px;font-size:13px;color:var(--text-secondary);line-height:1.6;"><strong style="color:var(--text);">Root Cause:</strong> ${esc(f.root_cause)}</div>` : ''}
                ${f.recommendation ? `<div style="margin-top:6px;font-size:13px;color:var(--text-secondary);line-height:1.6;"><strong style="color:var(--text);">Recommendation:</strong> ${esc(f.recommendation)}</div>` : ''}
                ${imgsHtml}
              </div>
            `;
          }).join('') + '</div>');
        }

        const resolvedChecks = Array.isArray(vqa.resolved_checks) ? vqa.resolved_checks : [];
        if (resolvedChecks.length > 0) {
          blocks.push(`
            <details style="margin-top:12px;">
              <summary style="cursor:pointer;font-weight:600;font-size:13px;">Visually Resolved Checks (${resolvedChecks.length})</summary>
              <div style="margin-top:8px;display:flex;flex-direction:column;gap:6px;">
                ${resolvedChecks.map(rc => `
                  <div style="padding:9px 12px;border:1px solid var(--line);border-radius:6px;font-size:12.5px;background:#fafbfc;">
                    <span class="badge pass">Resolved</span>
                    ${rc.check_id ? `<code class="badge">${esc(rc.check_id)}</code>` : ''}
                    <span>${esc(rc.resolution || '')}</span>
                  </div>
                `).join('')}
              </div>
            </details>
          `);
        }

        const rejected = Array.isArray(vqa.rejected_or_downgraded) ? vqa.rejected_or_downgraded : [];
        if (rejected.length > 0) {
          blocks.push(`
            <details style="margin-top:12px;">
              <summary style="cursor:pointer;font-weight:600;font-size:13px;">Verifier Audit Trail — Rejected / Downgraded Claims (${rejected.length})</summary>
              <div style="margin-top:8px;display:flex;flex-direction:column;gap:6px;">
                ${rejected.map(r => `
                  <div style="padding:9px 12px;border:1px solid var(--line);border-radius:6px;font-size:12.5px;background:#fafbfc;">
                    <span class="badge">${esc(r.action || 'pruned')}</span>
                    ${r.source_loop ? `<code class="badge">${esc(r.source_loop)}</code>` : ''}
                    <strong>${esc(r.original_claim || '')}</strong>
                    ${r.counter_evidence ? `<div style="margin-top:4px;color:var(--muted);">${esc(r.counter_evidence)}</div>` : ''}
                  </div>
                `).join('')}
              </div>
            </details>
          `);
        }

        $('visual-qa-body').innerHTML = blocks.join('');
      } else {
        vqaSec.hidden = true;
        if (vqaNav) vqaNav.hidden = true;
        setFindingsCollapsed(false);
      }

      setFrameIndex(0);
      updateVariantPairSelection();
      refreshMediaAvailabilityUI();
    }

    // Check if local --serve server is active
    if (location.protocol.startsWith('http')) {
      const wsQuery = activeReport.workspace_name ? `?workspace=${encodeURIComponent(activeReport.workspace_name)}` : '';
      fetch(`/api/status${wsQuery}`).then(r => r.ok ? r.json() : null).then(info => {
        if (info && info.server) {
          serverAvailable = true;
          serverVariants = new Set(info.variants || []);
          refreshMediaAvailabilityUI();
          if (!$('subview-pixel').hidden) loadSelectedVariantFrameToIC();
        }
      }).catch(() => {});
    }

    renderWorkspaceReport(activeReport);
  })();
  </script>
</body>
</html>
"""
