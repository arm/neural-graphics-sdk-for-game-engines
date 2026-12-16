# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

import json
from pathlib import Path
import sys
from typing import Any, Sequence

_TOOLS_DIR = Path(__file__).resolve().parents[2]
if str(_TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(_TOOLS_DIR))
from common import evaluate_integration_report_status  # noqa: E402

from .resolution import SIGN_PAIRS, build_replay_recommendation


class VariantPlanError(ValueError):
    pass


def _default_motion_scale() -> dict[str, Any]:
    return {
        "status": "inconclusive",
        "value": [1.0, 1.0],
        "candidates": [list(pair) for pair in SIGN_PAIRS],
        "confirmed_axes": {"x": False, "y": False},
        "reason": "Motion analysis report was not supplied; sweeping four sign candidates.",
    }


def _default_jitter_scale(is_nfru: bool, cancel_might_be_true: bool) -> dict[str, Any]:
    if is_nfru and not cancel_might_be_true:
        return {
            "status": "confirmed",
            "value": [1.0, 1.0],
            "candidates": [[1.0, 1.0]],
            "confirmed_axes": {"x": True, "y": True},
            "reason": "NFRU presentColor is unjittered and MotionVectorsJitterCancellation is disabled.",
        }
    if is_nfru:
        return {
            "status": "inconclusive",
            "value": [1.0, 1.0],
            "candidates": [list(pair) for pair in SIGN_PAIRS],
            "confirmed_axes": {"x": False, "y": False},
            "reason": (
                "NFRU MotionVectorsJitterCancellation may be active and motion analysis did not resolve "
                "JitterScale; retaining four sign candidates."
            ),
        }
    return {
        "status": "inconclusive",
        "value": [1.0, 1.0],
        "candidates": [list(pair) for pair in SIGN_PAIRS],
        "confirmed_axes": {"x": False, "y": False},
        "reason": "Jitter analysis report was not supplied; sweeping four sign candidates.",
    }


def _default_reverse_z() -> dict[str, Any]:
    return {
        "status": "inconclusive",
        "value": None,
        "candidates": [None],
        "reason": "Depth analysis report was not supplied; preserving sequence ReverseZ setting.",
    }


def _default_flip_depth() -> dict[str, Any]:
    return {
        "status": "inconclusive",
        "value": False,
        "candidates": [False],
        "reason": "Depth analysis report was not supplied; preserving FlipDepth=false.",
    }


def _default_cancellation() -> dict[str, Any]:
    return {
        "status": "inconclusive",
        "value": None,
        "candidates": [None],
        "reason": "Motion cancellation was not analyzed; preserving sequence metadata setting.",
    }


def _read_sequence_declared_cancellation(dataset_root: Path, seq_id: str) -> bool:
    seq_path = dataset_root / f"{seq_id}.json"
    if not seq_path.is_file() or seq_path.is_symlink():
        return False
    try:
        data = json.loads(seq_path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError):
        return False
    return isinstance(data, dict) and data.get("MotionVectorsJitterCancellation") is True


def _default_transpose(is_nfru: bool) -> dict[str, Any]:
    if not is_nfru:
        return {
            "status": "inconclusive",
            "value": None,
            "candidates": [None],
            "reason": "NSS does not consume ViewProjection.",
        }
    return {
        "status": "inconclusive",
        "value": True,
        "candidates": [True, False],
        "reason": "Depth/ViewProjection analysis was not supplied; comparing NFRU loader default and alternate layout.",
    }


def build_variant_plan_from_reports(
    report_paths: Sequence[str | Path],
    *,
    dataset_override: str | Path | None = None,
    sequence_filter: str | None = None,
) -> dict[str, Any]:
    if not report_paths:
        raise VariantPlanError("At least one validation or analysis JSON report is required.")

    loaded: list[tuple[Path, dict[str, Any]]] = []
    for raw_path in report_paths:
        resolved = Path(raw_path).expanduser().resolve()
        try:
            payload = json.loads(resolved.read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
            raise VariantPlanError(f"Cannot read report {resolved}: {error}") from error
        if not isinstance(payload, dict):
            raise VariantPlanError(f"Report {resolved} must contain a JSON object.")
        if payload.get("status") == "NOT_APPLICABLE":
            continue
        loaded.append((resolved, payload))

    if not loaded:
        raise VariantPlanError("No applicable reports were provided to build a variant plan.")

    datasets = {str(Path(p["dataset"]).expanduser().resolve()) for _, p in loaded if p.get("dataset")}
    if dataset_override is not None:
        expected_ds = str(Path(dataset_override).expanduser().resolve())
        if datasets and datasets != {expected_ds}:
            raise VariantPlanError(f"Report dataset mismatch: expected {expected_ds}, got {sorted(datasets)}")
        dataset_str = expected_ds
    elif len(datasets) == 1:
        dataset_str = next(iter(datasets))
    else:
        raise VariantPlanError(f"Reports must reference a single dataset, got {sorted(datasets)}")

    profiles = {str(p["profile"]) for _, p in loaded if p.get("profile")}
    if len(profiles) != 1:
        raise VariantPlanError(f"Reports must share a single profile, got {sorted(profiles)}")
    profile = next(iter(profiles))
    is_nfru = profile.startswith("nfru-")
    sample = "nfru" if is_nfru else "nss"

    scales = {str(p["scale"]) for _, p in loaded if p.get("scale")}
    if len(scales) != 1:
        raise VariantPlanError(f"Reports must share a single scale, got {sorted(scales)}")
    scale = next(iter(scales))

    sequence_ids: list[str] = []
    for _, payload in loaded:
        for seq_entry in payload.get("sequences") or []:
            seq_id = seq_entry.get("sequence")
            if isinstance(seq_id, str) and seq_id not in sequence_ids:
                if sequence_filter is None or seq_id == sequence_filter:
                    sequence_ids.append(seq_id)

    spec_reports = [
        p for _, p in loaded
        if p.get("check_mode") == "spec-check" or p.get("skill") == "dataset-spec-check"
    ]
    integration_reports = [p for _, p in loaded if p not in spec_reports]
    complete_scan = all(bool(p.get("complete_scan", True)) for _, p in loaded)
    if spec_reports:
        spec_status = (
            "FAIL"
            if any(
                p.get("status") != "PASS"
                or p.get("replayable") is False
                or p.get("complete_scan") is False
                for p in spec_reports
            )
            else "PASS"
        )
        replayable = complete_scan and all(
            bool(p.get("replayable", True)) and p.get("complete_scan") is not False
            for p in spec_reports
        )
    else:
        spec_status = "NOT_RUN"
        replayable = complete_scan and all(bool(p.get("replayable", True)) for _, p in loaded)

    replayable_ranges: dict[str, dict[str, Any]] = {}
    for _, payload in loaded:
        for seq_entry in payload.get("sequences") or []:
            if not isinstance(seq_entry, dict):
                continue
            sid = seq_entry.get("sequence")
            rr = seq_entry.get("replayable_range")
            if isinstance(sid, str) and isinstance(rr, dict) and sid in sequence_ids:
                if sid not in replayable_ranges or payload in spec_reports:
                    replayable_ranges[sid] = dict(rr)

    if integration_reports:
        exclude_spec = bool(spec_reports)
        integration_status = (
            "FAIL"
            if any(
                evaluate_integration_report_status(p, exclude_spec_check=exclude_spec) == "FAIL"
                for p in integration_reports
            )
            else "PASS"
        )
    else:
        integration_status = "NOT_RUN"

    if not replayable or spec_status == "FAIL" or integration_status == "FAIL":
        overall_status = "FAIL"
    else:
        overall_status = "PASS"

    plan_sequences: dict[str, dict[str, Any]] = {}
    for seq_id in sequence_ids:
        merged_params: dict[str, dict[str, Any]] = {}
        for _, payload in loaded:
            for seq_entry in payload.get("sequences") or []:
                if seq_entry.get("sequence") != seq_id:
                    continue
                param_res = seq_entry.get("parameter_resolution") or {}
                for key in (
                    "motion_vector_scale",
                    "jitter_scale",
                    "reverse_z",
                    "flip_depth",
                    "motion_vectors_jitter_cancellation",
                    "transpose_view_projection",
                    "tonemap",
                ):
                    cand = param_res.get(key)
                    if isinstance(cand, dict) and (
                        key not in merged_params
                        or cand.get("status") == "confirmed"
                        or (
                            cand.get("status") == "partially_confirmed"
                            and merged_params[key].get("status") != "confirmed"
                        )
                    ):
                        merged_params[key] = cand

        mv_param = merged_params.get("motion_vector_scale") or _default_motion_scale()
        cancel_param = merged_params.get("motion_vectors_jitter_cancellation") or _default_cancellation()
        reverse_z_param = merged_params.get("reverse_z") or _default_reverse_z()
        flip_param = merged_params.get("flip_depth") or _default_flip_depth()
        transpose_param = merged_params.get("transpose_view_projection") or _default_transpose(is_nfru)

        cancel_cands = cancel_param.get("candidates") or []
        seq_declared_cancel = _read_sequence_declared_cancellation(Path(dataset_str), seq_id)
        cancel_might_be_true = (True in cancel_cands) or (None in cancel_cands and seq_declared_cancel)

        if is_nfru and not cancel_might_be_true:
            jit_param = _default_jitter_scale(True, False)
        else:
            jit_param = merged_params.get("jitter_scale") or _default_jitter_scale(
                is_nfru, cancel_might_be_true
            )

        parameters = {
            "motion_vector_scale": mv_param,
            "jitter_scale": jit_param,
            "reverse_z": reverse_z_param,
            "flip_depth": flip_param,
            "motion_vectors_jitter_cancellation": cancel_param,
            "transpose_view_projection": transpose_param,
        }
        if is_nfru and isinstance(merged_params.get("tonemap"), dict):
            parameters["tonemap"] = merged_params["tonemap"]
        plan_sequences[seq_id] = build_replay_recommendation(parameters)

    input_color_spaces: dict[str, str] = {}
    for _, payload in loaded:
        for seq_entry in payload.get("sequences") or []:
            if not isinstance(seq_entry, dict):
                continue
            sid = seq_entry.get("sequence")
            ics = seq_entry.get("input_color_space")
            if isinstance(sid, str) and isinstance(ics, str) and sid in sequence_ids:
                input_color_spaces[sid] = ics

    blocking_findings: list[dict[str, Any]] = []
    if not replayable:
        blocking_sources = spec_reports if spec_reports else [p for _, p in loaded]
        seen_blocking: dict[tuple[str, str | None], dict[str, Any]] = {}
        for src_payload in blocking_sources:
            src_blocking = src_payload.get("blocking_findings")
            if not isinstance(src_blocking, list):
                continue
            for item in src_blocking:
                if not isinstance(item, dict) or not item.get("check_id"):
                    continue
                item_seq = item.get("sequence")
                if sequence_filter is not None and item_seq not in (None, sequence_filter):
                    continue
                key = (str(item["check_id"]), item_seq)
                if key not in seen_blocking:
                    seen_blocking[key] = dict(item)
        blocking_findings = list(seen_blocking.values())

    return {
        "schema_version": 1,
        "skill": "plan-variants",
        "dataset": dataset_str,
        "profile": profile,
        "sample": sample,
        "scale": scale,
        "complete_scan": complete_scan,
        "replayable": replayable,
        "replayable_ranges": replayable_ranges,
        "blocking_findings": blocking_findings,
        "input_color_spaces": input_color_spaces,
        "spec_status": spec_status,
        "integration_status": integration_status,
        "status": overall_status,
        "source_reports": [str(path) for path, _ in loaded],
        "replay_recommendation": {
            "schema_version": 1,
            "sequences": plan_sequences,
        },
    }
