# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

import json
import math
from dataclasses import dataclass, field
from typing import Any

from .profiles import ProfileError, is_lane_required, load_profile


VALIDATOR_VERSION = "0.2.0"
SEVERITY_ORDER = {"fatal": -1, "error": 0, "warning": 1, "info": 2}
REPLAYABLE_ERROR_CHECK_IDS = frozenset({
    "dimensions.scale_mismatch",
    "jitter.out_of_range",
    "jitter.coverage",
    "jitter.temporal_window_degeneration",
    "jitter.declaration.conflict",
    "jitter.unjittered_claim.actually_jittered",
    "jitter.jittered_claim.actually_unjittered",
    "jitter.scale.mismatch",
    "jitter.unjitter_residual_shake",
    "motion.scale.mismatch",
    "motion.all_zero_on_dynamic_scene",
    "motion.jitter_cancellation.mismatch",
    "motion.precision.severe_quantization",
    "depth.viewproj_convention.mismatch",
    "depth.reverse_z.mismatch",
    "metadata.viewproj.jittered",
    "exposure.clipped_dark",
    "exposure.clipped_bright",
    "optical_flow.pairing.mismatch",
})


def expected_frame_timelines(expected: Any) -> list[list[int]]:
    candidates: list[list[int]] = []
    if isinstance(expected, list) and all(isinstance(x, int) and not isinstance(x, bool) for x in expected):
        candidates.append(expected)
    elif isinstance(expected, dict):
        for val in expected.values():
            if isinstance(val, list) and all(isinstance(x, int) and not isinstance(x, bool) for x in val):
                candidates.append(val)
    return candidates


def _is_contiguous_prefix_of_expected(observed: Any, expected: Any) -> bool:
    if (
        not isinstance(observed, list)
        or len(observed) < 2
        or not all(isinstance(x, int) and not isinstance(x, bool) for x in observed)
    ):
        return False
    return any(
        len(cand) >= len(observed) and cand[: len(observed)] == observed
        for cand in expected_frame_timelines(expected)
    )


def _json_safe(value: Any) -> Any:
    if isinstance(value, float) and not math.isfinite(value):
        if math.isnan(value):
            return "NaN"
        return "Infinity" if value > 0 else "-Infinity"
    if isinstance(value, dict):
        return {key: _json_safe(item) for key, item in value.items()}
    if isinstance(value, (list, tuple)):
        return [_json_safe(item) for item in value]
    return value


@dataclass(frozen=True)
class Finding:
    severity: str
    check_id: str
    message: str
    remediation: str
    sequence: str | None = None
    frame: int | None = None
    path: str | None = None
    observed: Any = None
    expected: Any = None

    def sort_key(self) -> tuple[Any, ...]:
        return (
            SEVERITY_ORDER[self.severity],
            self.check_id,
            self.sequence or "",
            self.frame if self.frame is not None else -1,
            self.path or "",
            self.message,
        )

    def to_dict(self) -> dict[str, Any]:
        return _json_safe({
            "severity": self.severity,
            "check_id": self.check_id,
            "message": self.message,
            "sequence": self.sequence,
            "frame": self.frame,
            "path": self.path,
            "observed": self.observed,
            "expected": self.expected,
            "remediation": self.remediation,
        })


@dataclass
class ValidationReport:
    dataset: str
    profile: str
    use_case: str
    scale: str
    warning_policy: str
    jitter_mode: str = "auto"
    check_mode: str = "all"
    skill: str | None = None
    not_applicable_reason: str | None = None
    prediction_dir: str | None = None
    expected_frames: list[int] | None = None
    sequences: list[dict[str, Any]] = field(default_factory=list)
    findings: list[Finding] = field(default_factory=list)
    complete_scan: bool = True
    files_scanned: int = 0
    replay_recommendations: dict[str, dict[str, Any]] = field(default_factory=dict)

    def _is_replayable_frame_alignment(self, finding: Finding) -> bool:
        if not finding.check_id.endswith(".frame_alignment"):
            return False
        seq_entry = next(
            (s for s in self.sequences if s.get("sequence") == finding.sequence),
            None,
        )
        if not isinstance(seq_entry, dict):
            return False
        try:
            profile_lanes = load_profile(self.profile).get("lanes", {})
            required_lane_names = {
                name
                for name, spec in profile_lanes.items()
                if isinstance(spec, dict) and is_lane_required(spec, self.use_case)
            }
        except ProfileError:
            required_lane_names = {"color", "depth", "motion"}
        required_lanes = [
            lane
            for lane in seq_entry.get("lanes", [])
            if isinstance(lane, dict) and lane.get("name") in required_lane_names
        ]
        if not required_lanes:
            return False
        required_check_ids = {
            f"lane.{name}.frame_alignment" for name in required_lane_names
        }
        if finding.check_id not in required_check_ids:
            return True
        if not _is_contiguous_prefix_of_expected(finding.observed, finding.expected):
            return False
        first_frame = finding.observed[0]
        if first_frame != 0:
            return False
        req_align_findings = [
            f
            for f in self.findings
            if f.sequence == finding.sequence and f.check_id in required_check_ids
        ]
        if not all(_is_contiguous_prefix_of_expected(f.observed, f.expected) for f in req_align_findings):
            return False
        if self.profile.startswith("nfru"):
            return all(
                lane.get("first_frame") == 0
                and isinstance(lane.get("last_frame"), int)
                and (int(lane["last_frame"]) // 2) + 1 >= 2
                for lane in required_lanes
            )
        return all(
            lane.get("first_frame") == 0
            and isinstance(lane.get("frame_count"), int)
            and int(lane["frame_count"]) >= 2
            for lane in required_lanes
        )

    def _is_blocking_finding(self, finding: Finding) -> bool:
        return (
            finding.severity in ("fatal", "error")
            and finding.check_id not in REPLAYABLE_ERROR_CHECK_IDS
            and not finding.check_id.endswith(".orphan_sequence")
            and not self._is_replayable_frame_alignment(finding)
        )

    def _sequence_replayable_range(self, seq_entry: dict[str, Any]) -> dict[str, Any]:
        seq_id = seq_entry.get("sequence")
        frame_count = int(seq_entry.get("frame_count") or 0)
        is_nfru = self.profile.startswith("nfru")
        step_stride = 2 if is_nfru else 1
        declared_steps = ((frame_count + 1) // 2) if is_nfru else frame_count
        try:
            profile_lanes = load_profile(self.profile).get("lanes", {})
            required_lane_names = {
                name
                for name, spec in profile_lanes.items()
                if isinstance(spec, dict) and is_lane_required(spec, self.use_case)
            }
        except ProfileError:
            required_lane_names = {"color", "depth", "motion"}

        required_lanes = [
            lane
            for lane in seq_entry.get("lanes", [])
            if isinstance(lane, dict) and lane.get("name") in required_lane_names
        ]
        seq_replayable = (
            self.complete_scan
            and len(required_lanes) >= len(required_lane_names)
            and declared_steps >= 2
            and not any(
                finding.sequence in (None, seq_id) and self._is_blocking_finding(finding)
                for finding in self.findings
            )
        )
        if not seq_replayable:
            return {
                "replayable": False,
                "contiguous_prefix_steps": 0,
                "declared_steps": declared_steps,
                "first_frame": None,
                "last_frame": None,
                "step_stride": step_stride,
                "truncated": False,
            }
        lane_steps: list[int] = []
        for lane in required_lanes:
            if is_nfru:
                last_f = lane.get("last_frame")
                if isinstance(last_f, int) and lane.get("first_frame") == 0:
                    lane_steps.append((last_f // 2) + 1)
                else:
                    lane_steps.append(0)
            else:
                cnt = lane.get("frame_count")
                if isinstance(cnt, int) and lane.get("first_frame") == 0:
                    lane_steps.append(cnt)
                else:
                    lane_steps.append(0)
        prefix_steps = min(declared_steps, min(lane_steps)) if lane_steps else 0
        if prefix_steps < 2:
            return {
                "replayable": False,
                "contiguous_prefix_steps": 0,
                "declared_steps": declared_steps,
                "first_frame": None,
                "last_frame": None,
                "step_stride": step_stride,
                "truncated": False,
            }
        last_frame = (prefix_steps - 1) * step_stride
        return {
            "replayable": True,
            "contiguous_prefix_steps": prefix_steps,
            "declared_steps": declared_steps,
            "first_frame": 0,
            "last_frame": last_frame,
            "step_stride": step_stride,
            "truncated": prefix_steps < declared_steps,
        }

    @property
    def replayable(self) -> bool:
        if self.not_applicable_reason is not None or self.prediction_dir is not None:
            return True
        if not self.sequences or not self.complete_scan:
            return False
        if any(self._is_blocking_finding(finding) for finding in self.findings):
            return False
        if self.check_mode in ("all", "spec-check"):
            seqs_with_lanes = [
                seq for seq in self.sequences
                if isinstance(seq, dict) and seq.get("lanes")
            ]
            if seqs_with_lanes and not all(
                self._sequence_replayable_range(seq)["replayable"]
                for seq in seqs_with_lanes
            ):
                return False
        return True

    def blocking_findings(self) -> list[dict[str, Any]]:
        """Return deduplicated replay-blocking errors and remediation steps."""
        if self.replayable:
            return []
        ordered = sorted(self.findings, key=Finding.sort_key)
        grouped: dict[tuple[str, str | None], dict[str, Any]] = {}
        for finding in ordered:
            if not self._is_blocking_finding(finding):
                continue
            key = (finding.check_id, finding.sequence)
            entry = grouped.get(key)
            if entry is None:
                grouped[key] = {
                    "check_id": finding.check_id,
                    "severity": finding.severity,
                    "count": 1,
                    "sequence": finding.sequence,
                    "message": finding.message,
                    "remediation": finding.remediation,
                }
            else:
                entry["count"] += 1
                if SEVERITY_ORDER[finding.severity] < SEVERITY_ORDER[entry["severity"]]:
                    entry["severity"] = finding.severity
        results = list(grouped.values())
        covered_sequences = {item["sequence"] for item in results}
        if not self.complete_scan and not results:
            results.append({
                "check_id": "scan.incomplete",
                "severity": "fatal",
                "count": 1,
                "sequence": None,
                "message": "Dataset scan did not complete.",
                "remediation": "Resolve fatal dataset discovery or schema errors and re-run validation.",
            })
        if not self.sequences and not results:
            results.append({
                "check_id": "sequence.missing",
                "severity": "fatal",
                "count": 1,
                "sequence": None,
                "message": "No valid sequences were discovered in the dataset.",
                "remediation": "Verify <sequence>.json and dataset directory layout.",
            })
        if self.check_mode in ("all", "spec-check"):
            for seq in self.sequences:
                if not isinstance(seq, dict) or not seq.get("lanes"):
                    continue
                sid = seq.get("sequence")
                if not self._sequence_replayable_range(seq)["replayable"]:
                    if None not in covered_sequences and sid not in covered_sequences:
                        results.append({
                            "check_id": "sequence.unreplayable_range",
                            "severity": "error",
                            "count": 1,
                            "sequence": sid,
                            "message": (
                                f"Sequence {sid or '0000'} lacks a contiguous aligned frame prefix "
                                "of at least 2 source steps starting at frame 0."
                            ),
                            "remediation": (
                                "Ensure all required lanes start at frame 0 with at least 2 contiguous "
                                "aligned source steps before replaying."
                            ),
                        })
        return results

    @property
    def status(self) -> str:
        if self.not_applicable_reason is not None:
            return "NOT_APPLICABLE"
        if self.prediction_dir is None and (not self.sequences or not self.complete_scan):
            return "FAIL"
        has_errors = any(finding.severity in ("fatal", "error") for finding in self.findings)
        warnings_fail = self.warning_policy == "fail" and any(
            finding.severity == "warning" for finding in self.findings
        )
        return "FAIL" if has_errors or warnings_fail else "PASS"

    def to_dict(self) -> dict[str, Any]:
        ordered_findings = sorted(self.findings, key=Finding.sort_key)
        finding_counts = {
            severity: sum(finding.severity == severity for finding in ordered_findings)
            for severity in ("fatal", "error", "warning", "info")
        }
        serialized_sequences: list[dict[str, Any]] = []
        include_replayable_range = (
            self.prediction_dir is None
            and self.not_applicable_reason is None
            and self.check_mode in ("all", "spec-check")
        )
        for seq_entry in self.sequences:
            if include_replayable_range and isinstance(seq_entry, dict) and seq_entry.get("lanes"):
                seq_copy = dict(seq_entry)
                seq_copy["replayable_range"] = self._sequence_replayable_range(seq_entry)
                serialized_sequences.append(seq_copy)
            else:
                serialized_sequences.append(seq_entry)
        payload: dict[str, Any] = {
            "schema_version": 1,
            "validator_version": VALIDATOR_VERSION,
            "dataset": self.dataset,
            "profile": self.profile,
            "use_case": self.use_case,
            "scale": self.scale,
            "warning_policy": self.warning_policy,
            "jitter_mode": self.jitter_mode,
            "check_mode": self.check_mode,
            "complete_scan": self.complete_scan,
            "replayable": self.replayable,
            "status": self.status,
            "summary": {
                "sequences": len(self.sequences),
                "files_scanned": self.files_scanned,
                "findings": {
                    "errors": finding_counts["error"] + finding_counts["fatal"],
                    "warnings": finding_counts["warning"],
                    "info": finding_counts["info"],
                },
            },
            "sequences": serialized_sequences,
            "findings": [finding.to_dict() for finding in ordered_findings],
        }
        if self.skill is not None:
            payload["skill"] = self.skill
        if self.not_applicable_reason is not None:
            payload["reason"] = self.not_applicable_reason
        if self.prediction_dir is not None:
            payload["prediction_dir"] = self.prediction_dir
        if self.not_applicable_reason is None and self.prediction_dir is None:
            payload["blocking_findings"] = self.blocking_findings()
        if self.expected_frames is not None:
            payload["expected_frames"] = self.expected_frames
        if self.replay_recommendations:
            payload["replay_recommendation"] = {
                "schema_version": 1,
                "sequences": self.replay_recommendations,
            }
        return _json_safe(payload)

    def to_json(self) -> str:
        return json.dumps(self.to_dict(), indent=2, ensure_ascii=False, allow_nan=False) + "\n"
