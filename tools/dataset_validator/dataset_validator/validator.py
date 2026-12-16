# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

from collections import Counter
import html
import json
import math
import os
import re
from pathlib import Path
from typing import Any, Sequence

import numpy as np
import OpenEXR

from .exr_reader import ExrReadError, MAX_IMAGE_PIXELS, exr_dimensions, read_exr, read_exr_rgb
from .model import Finding, ValidationReport
from .profiles import ProfileError, is_lane_required, load_profile
from .depth import (
    depth_motion_evidence,
    projection_reference,
    render_depth_previews,
    viewproj_jitter_evidence,
)
from .optical_flow import compare_optical_flow_pairs, optical_flow_pixel_scale
from .resolution import (
    MotionPair,
    analyze_motion_precision,
    build_replay_recommendation,
    estimate_pair_subpixel_shift as _estimate_pair_subpixel_shift,
    evaluate_unjitter_stability,
    motion_compensation_supported,
    resize_signal,
    resolve_jitter,
    resolve_motion,
)


USE_CASES = {"debug", "replay"}
WARNING_POLICIES = {"allow", "fail"}
JITTER_MODES = {"auto", "jittered", "unjittered"}
CHECK_MODES = (
    "all",
    "spec-check",
    "jitter",
    "exposure",
    "motion",
    "depth",
    "optical-flow",
)
UNJITTERED_NAME_PATTERN = re.compile(
    r"(?:^|[_\-\s/])(?:unjitter(?:ed)?|no[_\-]?jitter)(?:$|[_\-\s/])",
    re.IGNORECASE,
)
MAX_JITTER_VERIFY_PAIRS = 10
MAX_MV_VERIFY_PAIRS = 8
MAX_DEPTH_VERIFY_PAIRS = 6
MIN_DEPTH_VERIFY_PAIRS = 2
MIN_TEMPORAL_WINDOW_SAMPLES = 8
TEMPORAL_WINDOW_PHASE_FRACTION = 0.25
MAX_TEMPORAL_WINDOW_CENTROID_WARNING = 0.20
MAX_TEMPORAL_WINDOW_CENTROID_ERROR = 0.50
MAX_REPEAT_FREQUENCY_CV_WARNING = 0.50
JITTER_AXIS_EPSILON = 1e-8
JITTER_RANGE_EPSILON_PIXELS = 1e-5
MAX_EXPORTED_PHASE_SAMPLES = 64
MAX_EXPORTED_FRAME_SAMPLES = 256


class ValidationError(ValueError):
    pass


def infer_dataset_profile(
    dataset_path: str | Path,
    *,
    scale: str | None = None,
    sequence: str = "0000",
) -> str:
    root = Path(dataset_path).expanduser().resolve()
    effective_scale = resolve_dataset_scale(root, scale=scale, sequence=sequence)
    if (root / effective_scale / "motion_m2" / sequence).is_dir() or (root / effective_scale / "motion_m2").is_dir():
        return "nfru-replay-v1"
    if (root / effective_scale / "motion_t-2" / sequence).is_dir() or (root / effective_scale / "motion_t-2").is_dir():
        return "nfru-replay-legacy"
    if (
        (root / "optical_flow_p2").is_dir()
        or (root / "result" / f"nfru_{effective_scale}").is_dir()
        or (
            (root / "ground_truth").is_dir()
            and not any((root / effective_scale / lane).is_dir() for lane in ("colour", "color", "motion"))
        )
    ):
        return "nfru-replay-v1"
    return "nss-replay-v1"


def _quick_lane_dimensions(
    indexed_files: dict[int, Path],
    max_image_pixels: int | None,
) -> dict[str, int] | None:
    for frame_idx in sorted(indexed_files):
        path = indexed_files[frame_idx]
        try:
            with OpenEXR.File(str(path), header_only=True) as image:
                width, height = exr_dimensions(image)
                if max_image_pixels is not None and width > max_image_pixels // height:
                    return None
                return {"width": int(width), "height": int(height)}
        except (ExrReadError, OSError, RuntimeError, ValueError):
            return None
    return None


def _render_jitter_scatter_svg(
    jitter_report: dict[str, Any],
    sequence: str,
    svg_path: Path,
    artifact_base_dir: Path | None,
) -> str | None:
    points = jitter_report.get("sample_points") or []
    if not points:
        return None
    size = 320
    pad = 36
    inner = size - 2 * pad

    def _to_px(val: float, invert_y: bool = False) -> float:
        clamped = max(-0.6, min(0.6, float(val)))
        norm = (clamped + 0.6) / 1.2
        if invert_y:
            norm = 1.0 - norm
        return pad + norm * inner

    box_min = _to_px(-0.5)
    box_max = _to_px(0.5)
    box_w = box_max - box_min
    cx = _to_px(0.0)
    cy = _to_px(0.0, invert_y=True)

    circles = []
    for pt in points:
        px = _to_px(pt["x"])
        py = _to_px(pt["y"], invert_y=True)
        circles.append(
            f'<circle cx="{px:.2f}" cy="{py:.2f}" r="3.6" fill="#38bdf8" fill-opacity="0.88" stroke="#0f172a" stroke-width="0.8">'
            f'<title>idx {pt["index"]} (frame {pt["frame"]}): ({pt["x"]}, {pt["y"]})</title></circle>'
        )

    svg = (
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{size}" height="{size}" viewBox="0 0 {size} {size}">'
        f'<rect width="{size}" height="{size}" rx="8" fill="#0f172a"/>'
        f'<text x="{pad}" y="22" fill="#e2e8f0" font-family="monospace" font-size="12">'
        f'Seq {html.escape(sequence)} Jitter Phase ({len(points)} pts, phase={jitter_report.get("phase_length")})</text>'
        f'<rect x="{box_min:.2f}" y="{box_min:.2f}" width="{box_w:.2f}" height="{box_w:.2f}" '
        f'fill="#1e293b" stroke="#475569" stroke-width="1.2" stroke-dasharray="4 3"/>'
        f'<line x1="{cx:.2f}" y1="{pad}" x2="{cx:.2f}" y2="{size - pad}" stroke="#334155" stroke-width="1"/>'
        f'<line x1="{pad}" y1="{cy:.2f}" x2="{size - pad}" y2="{cy:.2f}" stroke="#334155" stroke-width="1"/>'
        f'<text x="{box_min:.2f}" y="{size - 12}" fill="#94a3b8" font-family="monospace" font-size="10">-0.5</text>'
        f'<text x="{cx - 8:.2f}" y="{size - 12}" fill="#94a3b8" font-family="monospace" font-size="10">0.0</text>'
        f'<text x="{box_max - 22:.2f}" y="{size - 12}" fill="#94a3b8" font-family="monospace" font-size="10">+0.5 px</text>'
        + "".join(circles)
        + "</svg>\n"
    )
    svg_path.parent.mkdir(parents=True, exist_ok=True)
    svg_path.write_text(svg, encoding="utf-8")
    if artifact_base_dir is not None:
        try:
            return Path(os.path.relpath(svg_path.resolve(), artifact_base_dir.resolve())).as_posix()
        except (OSError, ValueError):
            pass
    return svg_path.as_posix()


def _collect_motion_precision_samples(
    metadata: dict[str, Any],
    lane_files: dict[str, dict[int, Path]],
    motion_pairs: list[MotionPair],
    motion_multiplier: Sequence[float],
    max_image_pixels: int | None,
) -> list[tuple[int, np.ndarray, tuple[float, float], np.ndarray | None]]:
    frames_by_idx = _frame_metadata_by_index(metadata)
    motions = lane_files.get("motion", {})
    depths = lane_files.get("depth", {})
    if not motions:
        return []

    pair_by_frame = {pair.current_frame: pair for pair in motion_pairs}
    sorted_frames = sorted(motions)
    if len(sorted_frames) <= MAX_MV_VERIFY_PAIRS:
        chosen = sorted_frames
    else:
        idxs = np.linspace(0, len(sorted_frames) - 1, MAX_MV_VERIFY_PAIRS)
        chosen = sorted({sorted_frames[int(round(i))] for i in idxs})

    mult_x = float(motion_multiplier[0]) if len(motion_multiplier) > 0 else 1.0
    mult_y = float(motion_multiplier[1]) if len(motion_multiplier) > 1 else 1.0
    samples: list[tuple[int, np.ndarray, tuple[float, float], np.ndarray | None]] = []
    for frame_idx in chosen:
        if frame_idx in pair_by_frame:
            pair = pair_by_frame[frame_idx]
            motion_arr = pair.motion
            eff_scale = (pair.base_scale[0] * mult_x, pair.base_scale[1] * mult_y)
        else:
            motion_arr = _read_exr_motion_field(motions[frame_idx], max_image_pixels)
            if motion_arr is None:
                continue
            h, w = motion_arr.shape[:2]
            frame_meta = frames_by_idx.get(frame_idx, {})
            base = frame_meta.get("MotionVectorScale", [-w, -h])
            if not _is_finite_numeric_pair(base):
                continue
            eff_scale = (float(base[0]) * mult_x, float(base[1]) * mult_y)
        depth_arr = (
            _read_exr_2d_signal(depths[frame_idx], max_image_pixels, color=False)
            if frame_idx in depths
            else None
        )
        samples.append((frame_idx, motion_arr, eff_scale, depth_arr))
    return samples


def _is_non_negative_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool) and value >= 0


def _is_finite_float32(value: Any) -> bool:
    """Return whether value is a non-bool number that rounds to a finite float32."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return False
    try:
        if not math.isfinite(value):
            return False
        # Values like 3.4028235e+38 (FLT_MAX formatted with %.8g) exceed
        # float(np.finfo(np.float32).max) in float64 yet round back to finite FLT_MAX.
        with np.errstate(over="ignore"):
            return bool(np.isfinite(np.float32(value)))
    except OverflowError:
        return False


def _is_finite_numeric_pair(value: Any) -> bool:
    return (
        isinstance(value, list) and len(value) == 2
        and all(_is_finite_float32(item) for item in value)
    )


def _metadata_frame_index(frame_metadata: dict[str, Any]) -> int | None:
    has_frame = "Frame" in frame_metadata
    has_frame_number = "FrameNumber" in frame_metadata
    if has_frame and has_frame_number:
        frame = frame_metadata["Frame"]
        frame_number = frame_metadata["FrameNumber"]
        if (
            not _is_non_negative_int(frame)
            or not _is_non_negative_int(frame_number)
            or frame != frame_number
        ):
            return None
        return frame

    value = (
        frame_metadata.get("Frame")
        if has_frame
        else frame_metadata.get("FrameNumber")
    )
    return value if _is_non_negative_int(value) else None


def _relative_path(root: Path, path: Path) -> str:
    try:
        return path.relative_to(root).as_posix()
    except ValueError:
        return path.as_posix()


def _finding(
    report: ValidationReport,
    severity: str,
    check_id: str,
    message: str,
    remediation: str,
    *,
    sequence: str | None = None,
    frame: int | None = None,
    path: str | None = None,
    observed: Any = None,
    expected: Any = None,
) -> None:
    report.findings.append(
        Finding(
            severity=severity,
            check_id=check_id,
            message=message,
            remediation=remediation,
            sequence=sequence,
            frame=frame,
            path=path,
            observed=observed,
            expected=expected,
        )
    )


def _validate_camera_planes(
    report: ValidationReport,
    values: dict[str, Any],
    required_fields: list[str],
    metadata_path: Path,
    sequence: str,
    frame_number: int | None,
    *,
    depth_infinite: bool | None = None,
) -> None:
    relative_metadata_path = _relative_path(Path(report.dataset), metadata_path)
    for field_name in ("CameraNearPlane", "NearPlane", "CameraFarPlane", "FarPlane"):
        if field_name not in required_fields or field_name not in values:
            continue
        value = values[field_name]
        numeric = (
            isinstance(value, (int, float))
            and not isinstance(value, bool)
            and math.isfinite(float(value))
        )
        is_near = "Near" in field_name
        if numeric:
            numeric_value = float(value)
            if is_near:
                valid = numeric_value > 0.0
            elif depth_infinite is True:
                valid = True
            elif depth_infinite is False:
                valid = numeric_value > 0.0
            else:
                valid = numeric_value == -1.0 or numeric_value > 0.0
        else:
            valid = False
        if valid:
            continue
        if is_near:
            expected = "finite positive number"
            remediation = f"Export the positive {field_name} value used for this capture."
        elif depth_infinite is True:
            expected = "finite number"
            remediation = f"Export a finite {field_name} value."
        elif depth_infinite is False:
            expected = "finite positive number"
            remediation = f"Export a positive finite {field_name} when DepthInfinite is false."
        else:
            expected = "positive finite number or -1"
            remediation = f"Export a positive finite {field_name}, or -1 for an infinite far plane."
        _finding(
            report,
            "error",
            "metadata.camera_plane.invalid",
            f"Metadata field {field_name!r} is not a valid camera plane.",
            remediation,
            sequence=sequence,
            frame=frame_number,
            path=relative_metadata_path,
            observed={field_name: value},
            expected={field_name: expected},
        )


def _metadata_frame_numbers(
    report: ValidationReport,
    metadata: dict[str, Any],
    metadata_path: Path,
    sequence: str,
) -> list[int]:
    frames = metadata.get("Frames")
    relative_metadata_path = _relative_path(Path(report.dataset), metadata_path)
    if not isinstance(frames, list):
        _finding(
            report,
            "error",
            "metadata.frames.missing",
            "Sequence metadata does not contain a Frames array.",
            "Write one metadata object per captured frame in the Frames array.",
            sequence=sequence,
            path=relative_metadata_path,
            observed=type(frames).__name__,
            expected="array",
        )
        return []

    frame_numbers: list[int] = []
    invalid_entries: list[int] = []
    conflicting_entries: list[dict[str, Any]] = []
    for index, frame in enumerate(frames):
        if not isinstance(frame, dict):
            invalid_entries.append(index)
            continue

        frame_index = _metadata_frame_index(frame)
        if frame_index is not None:
            frame_numbers.append(frame_index)
        elif (
            "Frame" in frame
            and "FrameNumber" in frame
            and _is_non_negative_int(frame["Frame"])
            and _is_non_negative_int(frame["FrameNumber"])
        ):
            conflicting_entries.append(
                {
                    "entry": index,
                    "Frame": frame["Frame"],
                    "FrameNumber": frame["FrameNumber"],
                }
            )
        else:
            invalid_entries.append(index)

    if invalid_entries:
        _finding(
            report,
            "error",
            "metadata.frame_index.invalid",
            "One or more frame metadata entries have no valid integer Frame or FrameNumber index.",
            "Add a non-negative integer Frame or FrameNumber value to every frame metadata object.",
            sequence=sequence,
            path=relative_metadata_path,
            observed=invalid_entries,
            expected="integer Frame or FrameNumber value for every entry",
        )

    if conflicting_entries:
        _finding(
            report,
            "error",
            "metadata.frame_index.conflict",
            "Frame and FrameNumber disagree in one or more metadata entries.",
            "Make both index fields equal, or provide only one of them.",
            sequence=sequence,
            path=relative_metadata_path,
            observed=conflicting_entries,
            expected="matching non-negative integer Frame and FrameNumber values",
        )

    if len(frame_numbers) != len(set(frame_numbers)):
        duplicates = sorted({frame for frame in frame_numbers if frame_numbers.count(frame) > 1})
        _finding(
            report,
            "error",
            "metadata.frame_index.duplicate",
            "Frame metadata contains duplicate frame indices.",
            "Capture or regenerate metadata so each frame index appears exactly once.",
            sequence=sequence,
            path=relative_metadata_path,
            observed=duplicates,
            expected="unique frame indices",
        )

    # Frames array order is not semantic; replay uses each entry's explicit frame index.
    sorted_frames = sorted(set(frame_numbers))
    expected_frames = list(range(len(frames)))
    if sorted_frames != expected_frames:
        missing = sorted(set(expected_frames) - set(sorted_frames))
        out_of_range = sorted(set(sorted_frames) - set(expected_frames))
        _finding(
            report,
            "error",
            "metadata.frame_index.range",
            "Frame metadata indices must cover every replay frame exactly once.",
            "Use each integer Frame or FrameNumber index from zero through the last Frames entry exactly once.",
            sequence=sequence,
            path=relative_metadata_path,
            observed={"frames": sorted_frames, "missing": missing, "out_of_range": out_of_range},
            expected=expected_frames,
        )

    declared_count = metadata.get("Samples", {}).get("Count") if isinstance(metadata.get("Samples"), dict) else None
    if not _is_non_negative_int(declared_count):
        _finding(
            report,
            "error",
            "metadata.samples.count.invalid",
            "Samples.Count is missing or is not an integer.",
            "Set Samples.Count to the number of frame metadata entries.",
            sequence=sequence,
            path=relative_metadata_path,
            observed=declared_count,
            expected=len(frames),
        )
    elif declared_count != len(frames):
        _finding(
            report,
            "error",
            "metadata.samples.count.mismatch",
            "Samples.Count does not match the number of frame metadata entries.",
            "Update Samples.Count or recapture the incomplete metadata sequence.",
            sequence=sequence,
            path=relative_metadata_path,
            observed=declared_count,
            expected=len(frames),
        )

    return sorted_frames


def _validate_required_frame_fields(
    report: ValidationReport,
    metadata: dict[str, Any],
    metadata_path: Path,
    sequence: str,
    required_fields: list[str],
    *,
    depth_infinite: bool | None = None,
) -> None:
    relative_metadata_path = _relative_path(Path(report.dataset), metadata_path)
    frames = metadata.get("Frames")
    if not isinstance(frames, list):
        return

    for frame_metadata in frames:
        if not isinstance(frame_metadata, dict):
            continue
        frame_number = _metadata_frame_index(frame_metadata)
        for field_name in required_fields:
            if field_name == "Frame" or field_name in frame_metadata:
                continue
            _finding(
                report,
                "error",
                "metadata.frame_field.missing",
                f"Frame metadata field {field_name!r} is missing.",
                f"Export {field_name!r} for every frame required by the selected profile.",
                sequence=sequence,
                frame=frame_number if _is_non_negative_int(frame_number) else None,
                path=relative_metadata_path,
                observed=sorted(frame_metadata),
                expected=field_name,
            )

        for field_name in ("FovX", "FovY"):
            if field_name not in required_fields or field_name not in frame_metadata:
                continue
            value = frame_metadata[field_name]
            if (
                not isinstance(value, (int, float))
                or isinstance(value, bool)
                or not math.isfinite(float(value))
                or float(value) <= 0.0
            ):
                _finding(
                    report,
                    "error",
                    "metadata.fov.invalid",
                    f"Frame metadata field {field_name!r} is not a finite positive number.",
                    f"Export the positive {field_name} value used for this frame.",
                    sequence=sequence,
                    frame=frame_number if _is_non_negative_int(frame_number) else None,
                    path=relative_metadata_path,
                    observed={field_name: value},
                    expected={field_name: "finite positive number"},
                )

        if "MotionVectorScale" in frame_metadata and not _is_finite_numeric_pair(frame_metadata["MotionVectorScale"]):
            _finding(
                report, "error", "metadata.motion_vector_scale.invalid",
                "MotionVectorScale must contain two finite float32-representable numbers.",
                "Export a finite per-axis scale converting raw motion to backward render pixels.",
                sequence=sequence, frame=frame_number, path=relative_metadata_path,
                observed=frame_metadata["MotionVectorScale"], expected="[finite float32 x, finite float32 y]",
            )

        if "ViewProjection" in frame_metadata:
            matrix = frame_metadata["ViewProjection"]
            valid_matrix = (
                isinstance(matrix, list)
                and len(matrix) == 16
                and all(
                    isinstance(value, (int, float))
                    and not isinstance(value, bool)
                    and math.isfinite(float(value))
                    for value in matrix
                )
            )
            if not valid_matrix:
                _finding(
                    report,
                    "error",
                    "metadata.view_projection.invalid",
                    "Frame ViewProjection is not a finite 4x4 matrix.",
                    "Export ViewProjection as 16 finite numeric values in the documented order.",
                    sequence=sequence,
                    frame=frame_number if _is_non_negative_int(frame_number) else None,
                    path=relative_metadata_path,
                    observed=matrix,
                    expected="array of 16 finite numbers",
                )

        _validate_camera_planes(
            report,
            frame_metadata,
            required_fields,
            metadata_path,
            sequence,
            frame_number if _is_non_negative_int(frame_number) else None,
            depth_infinite=depth_infinite,
        )


def _validate_target_resolution(
    report: ValidationReport,
    metadata: dict[str, Any],
    metadata_path: Path,
    sequence: str,
) -> tuple[int, int] | None:
    target_resolution = metadata.get("TargetResolution")
    if target_resolution is None:
        return None

    width = target_resolution.get("X") if isinstance(target_resolution, dict) else None
    height = target_resolution.get("Y") if isinstance(target_resolution, dict) else None
    valid_width = isinstance(width, int) and not isinstance(width, bool) and width > 0
    valid_height = isinstance(height, int) and not isinstance(height, bool) and height > 0
    if not valid_width or not valid_height:
        _finding(
            report,
            "error",
            "metadata.target_resolution.invalid",
            "TargetResolution must contain positive integer X and Y dimensions.",
            "Set TargetResolution.X and TargetResolution.Y to the exported target dimensions.",
            sequence=sequence,
            path=_relative_path(Path(report.dataset), metadata_path),
            observed=target_resolution,
            expected={"X": "positive integer", "Y": "positive integer"},
        )
        return None
    return width, height


def _resolve_lane_directory(
    dataset_root: Path,
    alternatives: list[str],
    sequence: str,
    scale: str,
) -> Path | None:
    for template in alternatives:
        candidate = dataset_root / template.format(sequence=sequence, scale=scale)
        if candidate.is_dir():
            return candidate
    return None


def _frames_for_cadence(frame_numbers: list[int], cadence: str) -> list[int]:
    if cadence == "all":
        return frame_numbers
    if cadence == "even":
        return [frame for frame in frame_numbers if frame % 2 == 0]
    if cadence == "odd":
        return [frame for frame in frame_numbers if frame % 2 != 0]
    if cadence in ("midpoints_between_even", "even_pair_starts"):
        even_frames = [frame for frame in frame_numbers if frame % 2 == 0]
        return [
            left if cadence == "even_pair_starts" else (left + right) // 2
            for left, right in zip(even_frames, even_frames[1:])
            if right - left == 2
        ]
    raise ValidationError(f"Unsupported frame cadence in profile: {cadence!r}")


def _scale_factor(scale: str) -> float:
    try:
        factor = float(scale[1:].replace("_", "."))
    except ValueError as error:
        raise ValidationError(
            f"Scale must use dataset directory form such as 'x2' or 'x1_7', got {scale!r}"
        ) from error
    if not math.isfinite(factor) or factor <= 0.0:
        raise ValidationError(f"Scale factor must be finite and positive, got {scale!r}")
    return factor


def _default_scale(metadata_paths: Sequence[Path]) -> str:
    for path in metadata_paths:
        try:
            metadata = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError):
            continue
        ratios = metadata.get("UpscalingRatiosIndices") if isinstance(metadata, dict) else None
        if isinstance(ratios, dict) and ratios:
            if _is_non_negative_int(ratios.get("x2_index")):
                return "x2"
            valid = [
                (val, key.removesuffix("_index"))
                for key, val in ratios.items()
                if isinstance(key, str) and key.startswith("x") and key.endswith("_index") and _is_non_negative_int(val)
            ]
            if valid:
                return min(valid)[1]
    return "x2"


def resolve_dataset_scale(
    dataset_path: str | Path,
    *,
    scale: str | None = None,
    sequence: str | None = None,
) -> str:
    if scale is not None:
        return scale
    root = Path(dataset_path).expanduser().resolve()
    if not root.is_dir():
        return "x2"
    metadata_paths: list[Path] = []
    for candidate in sorted(path for path in root.glob("*.json") if path.stem.isdigit()):
        try:
            resolved = candidate.resolve(strict=True)
        except OSError:
            continue
        if root in resolved.parents and resolved.is_file():
            metadata_paths.append(candidate)
    if not metadata_paths:
        return "x2"
    filtered = [p for p in metadata_paths if sequence is None or p.stem == sequence]
    return _default_scale(filtered or metadata_paths)


def _frame_metadata_by_index(metadata: dict[str, Any]) -> dict[int, dict[str, Any]]:
    frames = metadata.get("Frames", [])
    if not isinstance(frames, list):
        return {}
    indexed_frames: dict[int, dict[str, Any]] = {}
    for frame in frames:
        if not isinstance(frame, dict):
            continue
        frame_index = _metadata_frame_index(frame)
        if frame_index is not None:
            indexed_frames[frame_index] = frame
    return indexed_frames


def _repeating_phase_length(points: list[tuple[float, float]]) -> int:
    if not points:
        return 0
    rounded_points = [tuple(round(value, 8) for value in point) for point in points]
    for period in range(1, len(rounded_points)):
        if rounded_points[period] != rounded_points[0]:
            continue
        if all(
            point == rounded_points[index % period]
            for index, point in enumerate(rounded_points)
        ):
            return period
    return len(rounded_points)


def _parse_expected_frames_spec(
    spec: int | str | Sequence[int] | None,
    *,
    last_frame: int,
) -> tuple[str, list[int] | int] | None:
    if spec is None:
        return None
    if isinstance(spec, bool):
        raise ValidationError("expected_frames must be a positive integer or frame range")
    if isinstance(spec, int):
        if spec <= 0:
            raise ValidationError("expected_frames count must be positive")
        return ("count", spec)
    if isinstance(spec, str):
        text = spec.strip()
        if not text:
            raise ValidationError("expected_frames must not be empty")
        if text.isdigit():
            count = int(text)
            if count <= 0:
                raise ValidationError("expected_frames count must be positive")
            return ("count", count)
        frames: set[int] = set()
        for part in text.split(","):
            item = part.strip()
            if not item:
                raise ValidationError(f"Invalid empty item in expected_frames {spec!r}")
            if "-" in item:
                start_text, end_text = item.split("-", 1)
                if not start_text.strip().isdigit() or not end_text.strip().isdigit():
                    raise ValidationError(f"Invalid frame range in expected_frames: {item!r}")
                start = int(start_text.strip())
                end = int(end_text.strip())
                if end < start:
                    raise ValidationError(f"Frame range must be ascending: {item!r}")
                if end > last_frame:
                    raise ValidationError("expected_frames range exceeds the metadata timeline")
                frames.update(range(start, end + 1))
            elif item.isdigit():
                index = int(item)
                if index > last_frame:
                    raise ValidationError("expected_frames index exceeds the metadata timeline")
                frames.add(index)
            else:
                raise ValidationError(f"Invalid frame selector in expected_frames: {item!r}")
        return ("explicit", sorted(frames))
    if isinstance(spec, Sequence):
        parsed: list[int] = []
        for item in spec:
            if not _is_non_negative_int(item):
                raise ValidationError(f"Invalid frame index in expected_frames: {item!r}")
            if item > last_frame:
                raise ValidationError("expected_frames index exceeds the metadata timeline")
            parsed.append(int(item))
        if not parsed:
            raise ValidationError("expected_frames sequence must not be empty")
        return ("explicit", sorted(set(parsed)))
    raise ValidationError(f"Unsupported expected_frames value: {spec!r}")


def _expected_prediction_frames(
    frame_numbers: list[int],
    metadata: dict[str, Any],
    cadence: str,
    parsed_spec: tuple[str, list[int] | int] | None,
) -> list[int]:
    if parsed_spec is None:
        if cadence != "midpoints_between_even":
            return _frames_for_cadence(frame_numbers, cadence)
        parsed_spec = ("count", len(frame_numbers))

    mode, value = parsed_spec
    metadata_by_frame = _frame_metadata_by_index(metadata)
    if mode == "count":
        count = int(value)
        if cadence == "all":
            return frame_numbers[:count]
        if cadence == "even":
            return [f for f in frame_numbers if f % 2 == 0][:count]
        if cadence == "odd":
            return [f for f in frame_numbers if f % 2 != 0][:count]
        if cadence == "midpoints_between_even":
            even_frames = [f for f in frame_numbers if f % 2 == 0][:count]
            expected: list[int] = []
            for left, right in zip(even_frames, even_frames[1:]):
                if right - left != 2:
                    continue
                if bool(metadata_by_frame.get(right, {}).get("Reset", False)):
                    continue
                expected.append((left + right) // 2)
            return expected
        return _frames_for_cadence(frame_numbers[:count], cadence)

    explicit_frames = list(value)  # type: ignore[arg-type]
    if cadence == "midpoints_between_even":
        if all(frame % 2 == 1 for frame in explicit_frames):
            return explicit_frames
        even_frames = [f for f in explicit_frames if f % 2 == 0]
        return [
            (left + right) // 2
            for left, right in zip(even_frames, even_frames[1:])
            if right - left == 2
            and not bool(metadata_by_frame.get(right, {}).get("Reset", False))
        ]
    return _frames_for_cadence(explicit_frames, cadence)


def _indexed_exr_files(
    report: ValidationReport,
    dataset_root: Path,
    lane_directory: Path,
    sequence: str,
    lane_name: str,
    *,
    allow_external: bool = False,
) -> dict[int, Path]:
    indexed: dict[int, Path] = {}
    allowed_root = lane_directory.resolve() if allow_external else dataset_root
    for path in sorted(lane_directory.iterdir()):
        try:
            resolved = path.resolve(strict=True)
        except OSError as error:
            report.complete_scan = False
            _finding(
                report,
                "error",
                "file.path.unreadable",
                "An EXR path cannot be resolved.",
                "Repair or remove the broken file entry.",
                sequence=sequence,
                path=_relative_path(dataset_root, path),
                observed=str(error),
                expected="readable file under the dataset root",
            )
            continue
        if allowed_root not in resolved.parents:
            report.complete_scan = False
            _finding(
                report,
                "error",
                "file.path.outside_dataset",
                "A dataset file resolves outside the selected dataset root.",
                "Replace external links with files stored inside the dataset.",
                sequence=sequence,
                path=_relative_path(dataset_root, path),
                observed=str(resolved),
                expected=str(allowed_root),
            )
            continue
        if path.suffix.lower() != ".exr":
            continue
        if not resolved.is_file():
            _finding(
                report,
                "warning",
                "lane.file.unexpected",
                f"{lane_name} lane contains a non-file EXR entry; its contents were not scanned.",
                "Replace the entry with a readable EXR file or remove it from the frame directory.",
                sequence=sequence,
                path=_relative_path(dataset_root, path),
                observed="directory" if resolved.is_dir() else "non-file entry",
                expected="regular *.exr file",
            )
            continue
        try:
            frame = int(path.stem)
        except ValueError:
            report.complete_scan = False
            _finding(
                report,
                "error",
                "lane.frame_name.invalid",
                "An EXR has no numeric frame index and was not scanned.",
                "If this is a capture frame, restore its correct index; otherwise keep it outside the frame directory.",
                sequence=sequence,
                path=_relative_path(dataset_root, path),
                observed=path.name,
                expected="numeric .exr filename",
            )
            continue
        if frame in indexed:
            _finding(
                report,
                "error",
                "lane.frame_index.duplicate",
                f"{lane_name} lane contains duplicate numeric frame indices.",
                "Keep exactly one EXR file for each numeric frame index.",
                sequence=sequence,
                frame=frame,
                path=_relative_path(dataset_root, path),
                observed=[
                    _relative_path(dataset_root, indexed[frame]),
                    _relative_path(dataset_root, path),
                ],
                expected="one EXR file per frame index",
            )
            continue
        indexed[frame] = path
    return indexed


def _validate_exr_files(
    report: ValidationReport,
    dataset_root: Path,
    sequence: str,
    lane_name: str,
    lane_spec: dict[str, Any],
    indexed: dict[int, Path],
    max_image_pixels: int | None,
) -> dict[str, Any]:
    valid_dimensions: set[tuple[int, int]] = set()
    observed_channels: set[tuple[str, ...]] = set()
    expected_channels = set(lane_spec.get("channels", []))
    channel_aliases = set(lane_spec.get("channel_aliases", []))
    expected_pixel_types = set(lane_spec.get("pixel_types", []))
    value_range = lane_spec.get("value_range")
    channel_extrema: dict[str, dict[str, float]] = {}

    for frame, path in sorted(indexed.items()):
        relative_path = _relative_path(dataset_root, path)
        try:
            info = read_exr(path, max_pixels=max_image_pixels)
        except ExrReadError as error:
            report.complete_scan = False
            _finding(
                report,
                "error",
                "exr.unreadable",
                f"{lane_name} frame is not a readable OpenEXR image.",
                "Replace the damaged file or recapture the affected frame.",
                sequence=sequence,
                frame=frame,
                path=relative_path,
                observed=str(error),
                expected="readable OpenEXR image",
            )
            continue

        valid_dimensions.add((info.width, info.height))
        observed_channels.add(info.channels)
        actual_channels = set(info.channels)
        selected_channels = expected_channels
        channel_match = expected_channels <= actual_channels
        if not channel_match and len(expected_channels) == 1 and channel_aliases & actual_channels:
            selected_channels = {sorted(channel_aliases & actual_channels)[0]}
            channel_match = True
        if not channel_match:
            _finding(
                report,
                "error",
                "exr.channels.mismatch",
                f"{lane_name} frame does not contain the channels required by its profile.",
                "Export the lane using the documented channel layout.",
                sequence=sequence,
                frame=frame,
                path=relative_path,
                observed=sorted(actual_channels),
                expected={
                    "required": sorted(expected_channels),
                    "accepted_single_channel_aliases": sorted(channel_aliases),
                },
            )
            selected_channels = actual_channels

        mismatched_pixel_types = {
            channel: info.pixel_types[channel].rsplit(".", 1)[-1]
            for channel in sorted(selected_channels & actual_channels)
            if (
                expected_pixel_types
                and info.pixel_types[channel].rsplit(".", 1)[-1] not in expected_pixel_types
            )
        }
        if mismatched_pixel_types:
            _finding(
                report,
                "error",
                "exr.pixel_type.mismatch",
                f"{lane_name} frame uses an unsupported EXR pixel type.",
                "Export required channels using a floating-point EXR pixel type.",
                sequence=sequence,
                frame=frame,
                path=relative_path,
                observed=mismatched_pixel_types,
                expected=sorted(expected_pixel_types),
            )

        non_finite = {
            channel: {
                key: info.statistics[channel][key]
                for key in ("nan", "posinf", "neginf")
            }
            for channel in sorted(selected_channels & actual_channels)
            if any(info.statistics[channel][key] for key in ("nan", "posinf", "neginf"))
        }
        if non_finite:
            _finding(
                report,
                "error",
                "exr.non_finite",
                f"{lane_name} frame contains NaN or infinite values.",
                "Fix the capture source or recapture the affected frame without invalid pixels.",
                sequence=sequence,
                frame=frame,
                path=relative_path,
                observed=non_finite,
                expected="all required channel values are finite",
            )

        if value_range:
            minimum, maximum = (float(value) for value in value_range)
            outside = {}
            for channel in sorted(selected_channels & actual_channels):
                statistics = info.statistics[channel]
                observed_min = statistics["min"]
                observed_max = statistics["max"]
                if observed_min is None or observed_max is None:
                    continue
                if observed_min < minimum or observed_max > maximum:
                    outside[channel] = {
                        "min": observed_min,
                        "max": observed_max,
                    }
            if outside:
                _finding(
                    report,
                    "error",
                    "exr.value_range",
                    f"{lane_name} frame contains values outside the profile range.",
                    "Verify the exported value convention and scaling before using the dataset.",
                    sequence=sequence,
                    frame=frame,
                    path=relative_path,
                    observed=outside,
                    expected={"min": minimum, "max": maximum},
                )

        for channel in sorted(selected_channels & actual_channels):
            statistics = info.statistics[channel]
            observed_min = statistics["min"]
            observed_max = statistics["max"]
            if observed_min is None or observed_max is None:
                continue
            extrema = channel_extrema.setdefault(
                channel,
                {"min": observed_min, "max": observed_max},
            )
            extrema["min"] = min(extrema["min"], observed_min)
            extrema["max"] = max(extrema["max"], observed_max)

    if len(valid_dimensions) > 1:
        _finding(
            report,
            "error",
            "lane.dimensions.inconsistent",
            f"{lane_name} frames do not all have the same dimensions.",
            "Recapture or resize the lane so every frame uses one consistent resolution.",
            sequence=sequence,
            path=None,
            observed=[{"width": width, "height": height} for width, height in sorted(valid_dimensions)],
            expected="one width and height for the entire lane",
        )

    if lane_spec.get("content") == "motion" and expected_channels <= channel_extrema.keys():
        constant_values = {
            channel: channel_extrema[channel]["min"]
            for channel in sorted(expected_channels)
            if channel_extrema[channel]["min"] == channel_extrema[channel]["max"]
        }
        if len(constant_values) == len(expected_channels) and any(
            abs(value) > 1e-8 for value in constant_values.values()
        ):
            _finding(
                report,
                "warning",
                "motion.constant_non_zero",
                f"{lane_name} contains one constant non-zero vector across the scanned sequence.",
                "Confirm the capture with a warp diagnostic before applying any motion-vector correction.",
                sequence=sequence,
                observed=constant_values,
                expected="motion varies spatially or temporally, or is identically zero",
            )

    dimensions = next(iter(valid_dimensions)) if len(valid_dimensions) == 1 else None
    return {
        "dimensions": (
            {"width": dimensions[0], "height": dimensions[1]}
            if dimensions is not None
            else None
        ),
        "channel_layouts": [list(channels) for channels in sorted(observed_channels)],
        "value_ranges": channel_extrema,
    }


def _validate_jitter(
    report: ValidationReport,
    metadata: dict[str, Any],
    sequence: str,
    metadata_path: Path,
    frame_numbers: list[int],
    render_dimensions: dict[str, int] | None,
    jitter_spec: dict[str, Any],
    *,
    include_distribution_quality: bool = True,
) -> dict[str, Any] | None:
    if report.use_case not in jitter_spec.get("required_use_cases", []):
        return None

    relative_metadata_path = _relative_path(Path(report.dataset), metadata_path)
    if render_dimensions is None:
        _finding(
            report,
            "error",
            "jitter.render_dimensions.missing",
            "Jitter cannot be converted to render-pixel units because render dimensions are unavailable.",
            "Restore the required render-resolution image lanes.",
            sequence=sequence,
            path=relative_metadata_path,
            observed=None,
            expected="known render width and height",
        )
        return None

    indices = metadata.get("UpscalingRatiosIndices")
    scale_index_key = f"{report.scale.replace('.', '_')}_index"
    scale_index = indices.get(scale_index_key) if isinstance(indices, dict) else None
    if scale_index is None:
        _finding(
            report,
            "error",
            "jitter.scale_index.missing",
            "The selected scale has no jitter index in UpscalingRatiosIndices.",
            "Add the selected scale mapping or choose a scale present in the metadata.",
            sequence=sequence,
            path=relative_metadata_path,
            observed=indices,
            expected=scale_index_key,
        )
        return None
    if not _is_non_negative_int(scale_index):
        _finding(
            report,
            "error",
            "jitter.scale_index.invalid",
            "The selected scale's jitter index is not a non-negative integer.",
            "Set the scale index to the matching zero-based jitter array position.",
            sequence=sequence,
            path=relative_metadata_path,
            observed=scale_index,
            expected="non-negative integer",
        )
        return None

    metadata_by_frame = _frame_metadata_by_index(metadata)
    selected_frames = _frames_for_cadence(
        frame_numbers,
        jitter_spec.get("cadence", "all"),
    )

    samples: list[tuple[int, float, float]] = []
    sample_sources: list[str] = []
    jitter_keys = jitter_spec["keys"]
    source_counts: dict[str, int] = {str(key): 0 for key in jitter_keys}
    minimum, maximum = (float(value) for value in jitter_spec["range_pixels"])
    width = render_dimensions["width"]
    height = render_dimensions["height"]

    for frame_number in selected_frames:
        frame_metadata = metadata_by_frame.get(frame_number)
        if frame_metadata is None:
            continue
        jitter_values = None
        jitter_key = None
        present_jitter_values = {}
        for candidate_key in jitter_keys:
            if candidate_key not in frame_metadata:
                continue
            candidate_values = frame_metadata[candidate_key]
            present_jitter_values[candidate_key] = candidate_values
            if isinstance(candidate_values, list) and scale_index < len(candidate_values):
                jitter_key = candidate_key
                jitter_values = candidate_values
                break
        if jitter_values is None:
            if present_jitter_values:
                _finding(
                    report,
                    "error",
                    "jitter.scale_value.missing",
                    "Frame jitter does not contain the selected scale entry.",
                    "Export one jitter entry for every scale index declared by the dataset.",
                    sequence=sequence,
                    frame=frame_number,
                    path=relative_metadata_path,
                    observed=present_jitter_values,
                    expected={"scale_index": scale_index},
                )
            else:
                _finding(
                    report,
                    "error",
                    "jitter.missing",
                    "Frame metadata does not contain a supported jitter value.",
                    "Export the per-ratio jitter used to render this frame.",
                    sequence=sequence,
                    frame=frame_number,
                    path=relative_metadata_path,
                    observed=sorted(frame_metadata),
                    expected=jitter_keys,
                )
            continue

        jitter = jitter_values[scale_index]
        if not isinstance(jitter, dict):
            _finding(
                report,
                "error",
                "jitter.value.invalid",
                "Frame jitter entry is not an object.",
                "Store jitter as an object with numeric X and Y fields.",
                sequence=sequence,
                frame=frame_number,
                path=relative_metadata_path,
                observed=jitter,
                expected={"X": "number", "Y": "number"},
            )
            continue
        jitter_x = jitter.get("X")
        jitter_y = jitter.get("Y")
        if (
            not isinstance(jitter_x, (int, float))
            or isinstance(jitter_x, bool)
            or not isinstance(jitter_y, (int, float))
            or isinstance(jitter_y, bool)
        ):
            _finding(
                report,
                "error",
                "jitter.value.invalid",
                "Frame jitter X or Y value is not numeric.",
                "Store finite numeric X and Y jitter values.",
                sequence=sequence,
                frame=frame_number,
                path=relative_metadata_path,
                observed={"X": jitter_x, "Y": jitter_y},
                expected={"X": "number", "Y": "number"},
            )
            continue

        pixel_x = float(jitter_x) * width
        pixel_y = float(jitter_y) * height
        if not math.isfinite(pixel_x) or not math.isfinite(pixel_y):
            _finding(
                report,
                "error",
                "jitter.non_finite",
                "Frame jitter contains a NaN or infinite value.",
                "Fix the jitter generator or recapture the affected frame.",
                sequence=sequence,
                frame=frame_number,
                path=relative_metadata_path,
                observed={"x": pixel_x, "y": pixel_y},
                expected="finite render-pixel jitter",
            )
            continue
        samples.append((frame_number, pixel_x, pixel_y))
        resolved_source = str(jitter_key or "")
        sample_sources.append(resolved_source)
        if resolved_source:
            source_counts[resolved_source] = source_counts.get(resolved_source, 0) + 1
        if include_distribution_quality and (
            pixel_x < minimum - JITTER_RANGE_EPSILON_PIXELS
            or pixel_x > maximum + JITTER_RANGE_EPSILON_PIXELS
            or pixel_y < minimum - JITTER_RANGE_EPSILON_PIXELS
            or pixel_y > maximum + JITTER_RANGE_EPSILON_PIXELS
        ):
            _finding(
                report,
                "error",
                "jitter.out_of_range",
                "Frame jitter is outside the profile's render-pixel range.",
                "Verify jitter normalization, scale selection, and sign before recapturing.",
                sequence=sequence,
                frame=frame_number,
                path=relative_metadata_path,
                observed={"x": pixel_x, "y": pixel_y},
                expected={"min": minimum, "max": maximum, "units": "render pixels"},
            )

    expected_sample_count = len(selected_frames)
    if len(samples) != expected_sample_count:
        _finding(
            report,
            "error",
            "jitter.sample_count.mismatch",
            "The number of valid jitter samples does not match the selected metadata timeline.",
            "Provide one valid jitter sample for every frame selected by the profile cadence.",
            sequence=sequence,
            path=relative_metadata_path,
            observed={"valid_jitter_samples": len(samples)},
            expected={"selected_metadata_frames": expected_sample_count},
        )

    declared_frame_count = metadata.get("Samples", {}).get("Count") if isinstance(
        metadata.get("Samples"), dict
    ) else None
    if not samples:
        return {
            "declared_frame_count": declared_frame_count,
            "expected_sample_count": expected_sample_count,
            "frame_count": 0,
            "unique_count": 0,
        }
    if not include_distribution_quality:
        return {
            "declared_frame_count": declared_frame_count,
            "expected_sample_count": expected_sample_count,
            "frame_count": len(samples),
            "source_counts": source_counts,
        }

    all_points = [(x, y) for _, x, y in samples]
    all_zero_jitter = all(abs(x) <= 1e-6 and abs(y) <= 1e-6 for x, y in all_points)
    skip_unjittered_distribution_warnings = (
        report.jitter_mode != "jittered" and all_zero_jitter
    )
    phase_length = _repeating_phase_length(all_points)
    points = np.asarray(all_points[:phase_length], dtype=np.float64)
    rounded_points = [tuple(round(value, 8) for value in point) for point in points]
    unique_count = len(set(rounded_points))
    duplicate_fraction = 1.0 - (unique_count / phase_length)
    mean_x, mean_y = points.mean(axis=0)
    span_x, span_y = points.max(axis=0) - points.min(axis=0)
    quadrants = {
        (1 if x >= 0.0 else -1, 1 if y >= 0.0 else -1)
        for x, y in points
    }
    nearest_spacing = None
    if len(points) > 1:
        nearest_spacing = min(
            float(np.linalg.norm(points[left] - points[right]))
            for left in range(len(points))
            for right in range(left + 1, len(points))
        )
    correlation = None
    if len(points) > 1 and float(np.std(points[:, 0])) > 0.0 and float(np.std(points[:, 1])) > 0.0:
        correlation = float(np.corrcoef(points[:, 0], points[:, 1])[0, 1])

    min_phase_length = int(jitter_spec.get("min_phase_length", 32))
    if not skip_unjittered_distribution_warnings and (
        phase_length < min_phase_length or unique_count < min_phase_length
    ):
        _finding(
            report,
            "warning",
            "jitter.phase_length",
            f"Jitter sequence has fewer than {min_phase_length} unique samples in its repeating phase.",
            f"Use a low-discrepancy jitter phase with at least {min_phase_length} unique samples.",
            sequence=sequence,
            path=relative_metadata_path,
            observed={"phase_length": phase_length, "unique_count": unique_count},
            expected={"minimum_phase_length": min_phase_length},
        )

    max_duplicate_fraction = float(jitter_spec.get("max_duplicate_fraction", 1.0))
    if not skip_unjittered_distribution_warnings and duplicate_fraction > max_duplicate_fraction:
        _finding(
            report,
            "warning",
            "jitter.duplicates",
            "Jitter sequence contains too many duplicate sample positions.",
            "Use a longer, non-repeating sequence or correct repeated frame association.",
            sequence=sequence,
            path=relative_metadata_path,
            observed={"unique": unique_count, "phase_length": phase_length, "duplicate_fraction": duplicate_fraction},
            expected={"maximum_duplicate_fraction": max_duplicate_fraction},
        )

    max_abs_mean = float(jitter_spec.get("max_abs_mean_pixels", math.inf))
    if abs(mean_x) > max_abs_mean or abs(mean_y) > max_abs_mean:
        _finding(
            report,
            "warning",
            "jitter.centering",
            "Jitter sequence is not sufficiently centered around zero.",
            "Remove systematic jitter bias and regenerate the sequence.",
            sequence=sequence,
            path=relative_metadata_path,
            observed={"mean_x": float(mean_x), "mean_y": float(mean_y)},
            expected={"maximum_absolute_mean": max_abs_mean, "units": "render pixels"},
        )

    min_span = float(jitter_spec.get("min_span_pixels", 0.5))
    if (
        not skip_unjittered_distribution_warnings
        and phase_length >= 4
        and (span_x < min_span or span_y < min_span)
    ):
        _finding(
            report,
            "error",
            "jitter.coverage",
            "Jitter sequence does not cover the [-0.5, 0.5] pixel sample area.",
            "Use a sequence with wider X/Y coverage across [-0.5, 0.5] render pixels.",
            sequence=sequence,
            path=relative_metadata_path,
            observed={"span_x": float(span_x), "span_y": float(span_y)},
            expected={"minimum_span": min_span, "range_pixels": [minimum, maximum], "units": "render pixels"},
        )

    min_quadrants = int(jitter_spec.get("min_quadrants", 0))
    if not skip_unjittered_distribution_warnings and phase_length >= min_quadrants and len(quadrants) < min_quadrants:
        _finding(
            report,
            "warning",
            "jitter.quadrant_coverage",
            "Jitter sequence does not cover all required quadrants.",
            "Use an unbiased sequence that samples positive and negative X/Y offsets.",
            sequence=sequence,
            path=relative_metadata_path,
            observed={"quadrants": len(quadrants)},
            expected={"minimum_quadrants": min_quadrants},
        )

    min_spacing = float(jitter_spec.get("min_nearest_spacing_pixels", 0.0))
    if not skip_unjittered_distribution_warnings and nearest_spacing is not None and nearest_spacing < min_spacing:
        _finding(
            report,
            "warning",
            "jitter.spacing",
            "Jitter samples are closer together than the profile threshold.",
            "Regenerate the sequence with better-distributed sample positions.",
            sequence=sequence,
            path=relative_metadata_path,
            observed={"minimum_spacing": nearest_spacing},
            expected={"minimum_spacing": min_spacing, "units": "render pixels"},
        )

    max_abs_correlation = float(jitter_spec.get("max_abs_correlation", 1.0))
    if correlation is not None and abs(correlation) > max_abs_correlation:
        _finding(
            report,
            "warning",
            "jitter.correlation",
            "Jitter X and Y values are too strongly correlated.",
            "Use a two-dimensional low-discrepancy sequence without diagonal bias.",
            sequence=sequence,
            path=relative_metadata_path,
            observed={"correlation": correlation},
            expected={"maximum_absolute_correlation": max_abs_correlation},
        )

    all_rounded = [tuple(round(value, 8) for value in point) for point in all_points]
    repeat_counts = np.asarray(list(Counter(all_rounded).values()), dtype=np.float64)
    mean_repeat = float(np.mean(repeat_counts)) if len(repeat_counts) else 0.0
    repeat_frequency_cv = (
        float(np.std(repeat_counts) / mean_repeat)
        if len(repeat_counts) > 1 and mean_repeat > 0.0
        else 0.0
    )

    cadence_step = 2 if jitter_spec.get("cadence") == "even" else 1
    temporal_window_frames = max(
        MIN_TEMPORAL_WINDOW_SAMPLES,
        math.ceil(min_phase_length * TEMPORAL_WINDOW_PHASE_FRACTION),
    )
    contiguous_segments: list[list[tuple[int, float, float]]] = []
    for item in samples:
        if (
            not contiguous_segments
            or item[0] - contiguous_segments[-1][-1][0] != cadence_step
        ):
            contiguous_segments.append([item])
        else:
            contiguous_segments[-1].append(item)

    min_window_quadrants: int | None = None
    worst_window_start_frame: int | None = None
    max_window_centroid_pixels: float | None = None
    worst_centroid_start_frame: int | None = None
    for segment in contiguous_segments:
        if len(segment) < temporal_window_frames:
            continue
        for start in range(len(segment) - temporal_window_frames + 1):
            window = segment[start : start + temporal_window_frames]
            win_start_frame = int(window[0][0])
            win_quads = len(
                {
                    (1 if wx > 0.0 else -1, 1 if wy > 0.0 else -1)
                    for _, wx, wy in window
                    if abs(wx) > JITTER_AXIS_EPSILON and abs(wy) > JITTER_AXIS_EPSILON
                }
            )
            if min_window_quadrants is None or win_quads < min_window_quadrants:
                min_window_quadrants = win_quads
                worst_window_start_frame = win_start_frame
            win_pts = np.asarray([(wx, wy) for _, wx, wy in window], dtype=np.float64)
            win_centroid = float(np.linalg.norm(win_pts.mean(axis=0)))
            if (
                max_window_centroid_pixels is None
                or win_centroid > max_window_centroid_pixels
            ):
                max_window_centroid_pixels = win_centroid
                worst_centroid_start_frame = win_start_frame

    has_temporal_degeneration = not skip_unjittered_distribution_warnings and (
        min_window_quadrants is not None
        and (
            min_window_quadrants <= 1
            or (
                max_window_centroid_pixels is not None
                and max_window_centroid_pixels >= MAX_TEMPORAL_WINDOW_CENTROID_ERROR
            )
        )
    )
    has_temporal_coverage_warning = (
        not skip_unjittered_distribution_warnings
        and not has_temporal_degeneration
        and min_window_quadrants is not None
        and min_quadrants > 0
        and min_window_quadrants < min_quadrants
    )
    has_temporal_centering_warning = (
        not skip_unjittered_distribution_warnings
        and not has_temporal_degeneration
        and max_window_centroid_pixels is not None
        and max_window_centroid_pixels > MAX_TEMPORAL_WINDOW_CENTROID_WARNING
    )
    has_repeat_frequency_warning = (
        not skip_unjittered_distribution_warnings
        and len(all_points) >= min_phase_length
        and unique_count > 1
        and repeat_frequency_cv > MAX_REPEAT_FREQUENCY_CV_WARNING
    )

    if has_temporal_degeneration:
        _finding(
            report,
            "error",
            "jitter.temporal_window_degeneration",
            "A consecutive temporal jitter window exhibits severe directional clustering or centroid bias.",
            "Ensure consecutive frames step through all four sub-pixel quadrants without sustained directional bias.",
            sequence=sequence,
            path=relative_metadata_path,
            observed={
                "window_frames": temporal_window_frames,
                "min_window_quadrants": min_window_quadrants,
                "worst_window_start_frame": worst_window_start_frame,
                "max_window_centroid_pixels": max_window_centroid_pixels,
                "worst_centroid_start_frame": worst_centroid_start_frame,
            },
            expected={
                "minimum_window_quadrants_gt": 1,
                "maximum_window_centroid_pixels_lt": MAX_TEMPORAL_WINDOW_CENTROID_ERROR,
                "units": "render pixels",
            },
        )
    else:
        if has_temporal_coverage_warning:
            _finding(
                report,
                "warning",
                "jitter.temporal_window_coverage",
                "At least one consecutive temporal jitter window does not visit all four sign quadrants.",
                "Review ordered jitter offsets around the flagged interval if local sampling bias is suspected.",
                sequence=sequence,
                path=relative_metadata_path,
                observed={
                    "window_frames": temporal_window_frames,
                    "min_window_quadrants": min_window_quadrants,
                    "worst_window_start_frame": worst_window_start_frame,
                },
                expected={"window_quadrants": min_quadrants},
            )
        if has_temporal_centering_warning:
            _finding(
                report,
                "warning",
                "jitter.temporal_window_centering",
                "At least one consecutive temporal jitter window has elevated centroid bias.",
                "Prefer a low-discrepancy ordering whose local sliding windows stay centered near zero.",
                sequence=sequence,
                path=relative_metadata_path,
                observed={
                    "window_frames": temporal_window_frames,
                    "max_window_centroid_pixels": max_window_centroid_pixels,
                    "worst_centroid_start_frame": worst_centroid_start_frame,
                },
                expected={
                    "maximum_window_centroid_pixels": MAX_TEMPORAL_WINDOW_CENTROID_WARNING,
                    "units": "render pixels",
                },
            )

    if has_repeat_frequency_warning:
        _finding(
            report,
            "warning",
            "jitter.repeat_frequency",
            "Unique jitter sample positions repeat with uneven frequency across the sequence.",
            "Cycle uniformly through the jitter phase so all sub-pixel positions are sampled evenly.",
            sequence=sequence,
            path=relative_metadata_path,
            observed={
                "repeat_frequency_cv": repeat_frequency_cv,
                "unique_count": unique_count,
                "frame_count": len(all_points),
            },
            expected={"maximum_repeat_frequency_cv": MAX_REPEAT_FREQUENCY_CV_WARNING},
        )

    has_range_or_coverage_error = (
        any(px < minimum or px > maximum or py < minimum or py > maximum for _, px, py in samples)
        or (
            not skip_unjittered_distribution_warnings
            and phase_length >= 4
            and (span_x < min_span or span_y < min_span)
        )
        or has_temporal_degeneration
    )
    has_pattern_warning = not skip_unjittered_distribution_warnings and (
        phase_length < min_phase_length
        or unique_count < min_phase_length
        or duplicate_fraction > max_duplicate_fraction
        or abs(mean_x) > max_abs_mean
        or abs(mean_y) > max_abs_mean
        or (phase_length >= min_quadrants and len(quadrants) < min_quadrants)
        or (nearest_spacing is not None and nearest_spacing < min_spacing)
        or (correlation is not None and abs(correlation) > max_abs_correlation)
        or has_temporal_coverage_warning
        or has_temporal_centering_warning
        or has_repeat_frequency_warning
    )
    pattern_status = (
        "error"
        if has_range_or_coverage_error
        else "unjittered"
        if skip_unjittered_distribution_warnings
        else "warning"
        if has_pattern_warning
        else "pass"
    )
    sample_points = [
        {
            "index": idx,
            "frame": int(samples[idx][0]),
            "x": round(float(pt[0]), 6),
            "y": round(float(pt[1]), 6),
        }
        for idx, pt in enumerate(points[: min(len(points), MAX_EXPORTED_PHASE_SAMPLES)])
    ]
    frame_samples = [
        {
            "frame": int(samples[idx][0]),
            "x": round(float(samples[idx][1]), 6),
            "y": round(float(samples[idx][2]), 6),
            "source": sample_sources[idx],
        }
        for idx in range(min(len(samples), MAX_EXPORTED_FRAME_SAMPLES))
    ]

    return {
        "declared_frame_count": declared_frame_count,
        "expected_sample_count": expected_sample_count,
        "frame_count": len(samples),
        "phase_length": phase_length,
        "target_phase_length": min_phase_length,
        "unique_count": unique_count,
        "pattern_status": pattern_status,
        "source_counts": source_counts,
        "range_pixels": {
            "min_x": float(points[:, 0].min()),
            "max_x": float(points[:, 0].max()),
            "min_y": float(points[:, 1].min()),
            "max_y": float(points[:, 1].max()),
        },
        "mean_pixels": {"x": float(mean_x), "y": float(mean_y)},
        "span_pixels": {"x": float(span_x), "y": float(span_y)},
        "quadrants": len(quadrants),
        "temporal_window_frames": temporal_window_frames if min_window_quadrants is not None else None,
        "min_window_quadrants": min_window_quadrants,
        "worst_window_start_frame": worst_window_start_frame,
        "max_window_centroid_pixels": (
            round(max_window_centroid_pixels, 6)
            if max_window_centroid_pixels is not None
            else None
        ),
        "worst_centroid_start_frame": worst_centroid_start_frame,
        "repeat_frequency_cv": round(repeat_frequency_cv, 6),
        "minimum_spacing_pixels": nearest_spacing,
        "xy_correlation": correlation,
        "sample_points": sample_points,
        "frame_samples": frame_samples,
    }


def _read_dataset_config_tonemap(dataset_root: Path) -> bool | None:
    config_path = dataset_root / "config.json"
    if not config_path.is_file() or config_path.is_symlink():
        return None
    try:
        payload = json.loads(config_path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError):
        return None
    if isinstance(payload, dict) and isinstance(payload.get("Tonemap"), bool):
        return bool(payload["Tonemap"])
    return None


def _classify_nfru_input_color_space(
    color_files: Sequence[Path],
    config_tonemap: bool | None,
    max_pixels: int | None,
) -> dict[str, Any]:
    """Classify NFRU source EXR color space from pixel content independently of config.json Tonemap."""
    detected_cs = "hdr_linear"
    stats: dict[str, Any] = {}
    if color_files:
        limit = MAX_IMAGE_PIXELS if max_pixels is None else max_pixels
        sample_indices = sorted({0, len(color_files) // 2, len(color_files) - 1})
        min_val = math.inf
        max_val = -math.inf
        q8_fracs: list[float] = []
        q10_fracs: list[float] = []
        unique_255: set[int] = set()
        sampled = 0

        for idx in sample_indices:
            path = color_files[idx]
            try:
                with OpenEXR.File(str(path), separate_channels=True) as image:
                    width, height = exr_dimensions(image)
                    if width <= 0 or height <= 0 or width > limit // height:
                        continue
                    channels = image.channels()
                    if not ({"R", "G", "B"} <= set(channels)):
                        continue
                    raw_planes = [np.asarray(channels[c].pixels) for c in ("R", "G", "B")]
                    is_fp16 = all(p.dtype == np.float16 for p in raw_planes)
                    raw_rgb = np.stack(raw_planes, axis=-1)
                    rgb = raw_rgb.astype(np.float32)
            except Exception:
                continue
            finite_mask = np.isfinite(rgb)
            finite = rgb[finite_mask]
            if finite.size == 0:
                continue
            sampled += 1
            min_val = min(min_val, float(finite.min()))
            max_val = max(max_val, float(finite.max()))
            if is_fp16:
                raw_f16 = raw_rgb[finite_mask]
                rt8 = (np.rint(finite * 255.0) / 255.0).astype(np.float16)
                rt10 = (np.rint(finite * 1023.0) / 1023.0).astype(np.float16)
                q8_fracs.append(float(np.mean(raw_f16 == rt8)))
                q10_fracs.append(float(np.mean(raw_f16 == rt10)))
            else:
                scaled8 = finite * 255.0
                q8_fracs.append(float(np.mean(np.abs(scaled8 - np.rint(scaled8)) < 0.02)))
                scaled10 = finite * 1023.0
                q10_fracs.append(float(np.mean(np.abs(scaled10 - np.rint(scaled10)) < 0.02)))
            levels = np.unique(np.rint(np.clip(finite, 0.0, 1.0) * 255.0).astype(np.int32))
            unique_255.update(int(v) for v in levels)

        if sampled > 0:
            mean_q8 = float(np.mean(q8_fracs))
            mean_q10 = float(np.mean(q10_fracs))
            is_ldr = (
                min_val >= -0.001
                and max_val <= 1.001
                and len(unique_255) >= 8
                and (mean_q8 >= 0.98 or mean_q10 >= 0.98)
            )
            detected_cs = "ldr" if is_ldr else "hdr_linear"
            stats = {
                "min_value": round(min_val, 4),
                "max_value": round(max_val, 4),
                "q8_fraction": round(mean_q8, 4),
            }

    if isinstance(config_tonemap, bool):
        return {
            "status": "confirmed",
            "value": config_tonemap,
            "candidates": [config_tonemap],
            "input_color_space": detected_cs,
            "source": "config.json",
            **stats,
            "reason": (
                f"Dataset config.json explicitly sets Tonemap={str(config_tonemap).lower()} "
                f"(source EXR content classified as {detected_cs})."
            ),
        }

    if not stats:
        return {
            "status": "confirmed",
            "value": True,
            "candidates": [True],
            "input_color_space": "hdr_linear",
            "reason": "Could not sample color EXR statistics; defaulting to NFRU Reinhard tonemapping (Tonemap=true).",
        }

    if detected_cs == "ldr":
        return {
            "status": "confirmed",
            "value": False,
            "candidates": [False],
            "input_color_space": "ldr",
            **stats,
            "reason": (
                "Input ground_truth EXRs are already LDR [0, 1] (quantized display values); "
                "disabling NFRU Reinhard tonemapping (Tonemap=false) to avoid double-tonemapping."
            ),
        }
    return {
        "status": "confirmed",
        "value": True,
        "candidates": [True],
        "input_color_space": "hdr_linear",
        **stats,
        "reason": (
            "Input ground_truth EXRs are linear HDR; enabling NFRU Reinhard tonemapping "
            "(Tonemap=true, defaulting Exposure=e^2 when sequence Exposure <= 0)."
        ),
    }


def _read_exr_2d_signal(
    path: Path, max_pixels: int | None, *, color: bool = True
) -> np.ndarray | None:
    limit = MAX_IMAGE_PIXELS if max_pixels is None else max_pixels
    try:
        with OpenEXR.File(str(path), separate_channels=True) as image:
            width, height = exr_dimensions(image)
            if width <= 0 or height <= 0 or width > limit // height:
                return None
            channels = image.channels()
            if color and {"R", "G", "B"} <= set(channels):
                red = np.asarray(channels["R"].pixels, dtype=np.float32)
                green = np.asarray(channels["G"].pixels, dtype=np.float32)
                blue = np.asarray(channels["B"].pixels, dtype=np.float32)
                luma = np.maximum(0.2126 * red + 0.7152 * green + 0.0722 * blue, 0.0)
                return luma / (1.0 + luma)
            for key in ("R", "Y"):
                if key in channels:
                    return np.asarray(channels[key].pixels, dtype=np.float32)
            first_channel = next(iter(channels.values()), None)
            if first_channel is None:
                return None
            return np.asarray(first_channel.pixels, dtype=np.float32)
    except Exception:
        return None


def _read_exr_motion_field(path: Path, max_pixels: int | None) -> np.ndarray | None:
    limit = MAX_IMAGE_PIXELS if max_pixels is None else max_pixels
    try:
        with OpenEXR.File(str(path), separate_channels=True) as image:
            width, height = exr_dimensions(image)
            if width <= 0 or height <= 0 or width > limit // height:
                return None
            channels = image.channels()
            if "R" not in channels or "G" not in channels:
                return None
            mvx = np.asarray(channels["R"].pixels, dtype=np.float32)
            mvy = np.asarray(channels["G"].pixels, dtype=np.float32)
            if mvx.shape != mvy.shape or mvx.ndim != 2:
                return None
            return np.stack((mvx, mvy), axis=-1)
    except Exception:
        return None


def _extract_metadata_jitter_samples(
    metadata: dict[str, Any],
    scale: str,
    selected_frames: list[int],
    render_dimensions: dict[str, int] | None,
    jitter_spec: dict[str, Any],
) -> list[tuple[int, float, float]]:
    if render_dimensions is None:
        return []
    indices = metadata.get("UpscalingRatiosIndices")
    scale_index_key = f"{scale.replace('.', '_')}_index"
    scale_index = indices.get(scale_index_key) if isinstance(indices, dict) else None
    if not _is_non_negative_int(scale_index):
        return []
    metadata_by_frame = _frame_metadata_by_index(metadata)
    jitter_keys = jitter_spec.get("keys", [])
    width = render_dimensions["width"]
    height = render_dimensions["height"]
    samples: list[tuple[int, float, float]] = []
    for frame_number in selected_frames:
        frame_metadata = metadata_by_frame.get(frame_number)
        if frame_metadata is None:
            continue
        for candidate_key in jitter_keys:
            candidate_values = frame_metadata.get(candidate_key)
            if isinstance(candidate_values, list) and scale_index < len(candidate_values):
                entry = candidate_values[scale_index]
                if isinstance(entry, dict):
                    jx = entry.get("X")
                    jy = entry.get("Y")
                    if (
                        isinstance(jx, (int, float))
                        and not isinstance(jx, bool)
                        and isinstance(jy, (int, float))
                        and not isinstance(jy, bool)
                    ):
                        px = float(jx) * width
                        py = float(jy) * height
                        if math.isfinite(px) and math.isfinite(py):
                            samples.append((frame_number, px, py))
                break
    return samples


def _collect_motion_pairs(
    report: ValidationReport,
    metadata: dict[str, Any],
    sequence: str,
    lane_files: dict[str, dict[int, Path]],
    jitter_spec: dict[str, Any],
    render_dimensions: dict[str, int] | None,
    max_image_pixels: int | None,
) -> list[MotionPair]:
    frames = _frame_metadata_by_index(metadata)
    colors, motions = lane_files.get("color", {}), lane_files.get("motion", {})
    selected = _frames_for_cadence(sorted(set(colors) & set(motions) & set(frames)), jitter_spec.get("cadence", "all"))
    cadence = 2 if jitter_spec.get("cadence") == "even" else 1
    pairs = [
        (previous, current) for previous, current in zip(selected, selected[1:])
        if current - previous == cadence and not frames[current].get("Reset", False)
    ]
    samples = {
        index: (x, y) for index, x, y in _extract_metadata_jitter_samples(
            metadata, report.scale, selected, render_dimensions, jitter_spec,
        )
    }
    if not pairs:
        return []

    def _pair_has_motion(motion_arr: np.ndarray, base_scale: Sequence[float]) -> bool:
        scaled_x = np.abs(motion_arr[..., 0] * float(base_scale[0]))
        scaled_y = np.abs(motion_arr[..., 1] * float(base_scale[1]))
        mag = np.hypot(scaled_x, scaled_y)
        finite = mag[np.isfinite(mag)]
        if finite.size == 0:
            return False
        # Require at least a small moving foreground region (>= 0.5 px)
        return int(np.count_nonzero(finite >= 0.5)) >= 16

    uniform_indices = [
        int(i) for i in np.linspace(0, len(pairs) - 1, min(len(pairs), MAX_MV_VERIFY_PAIRS), dtype=int)
    ]
    # Deduplicate preserving order
    uniform_indices = list(dict.fromkeys(uniform_indices))

    # Fast check: if uniform samples lack motion, scan up to 64 strided motion EXRs to find active frames
    motion_cache: dict[int, np.ndarray | None] = {}

    def _load_motion(frame_num: int) -> np.ndarray | None:
        if frame_num not in motion_cache:
            motion_cache[frame_num] = _read_exr_motion_field(motions[frame_num], max_image_pixels)
        return motion_cache[frame_num]

    def _is_active_index(p_idx: int) -> bool:
        _, cur_f = pairs[p_idx]
        m = _load_motion(cur_f)
        if m is None or not np.all(np.isfinite(m)):
            return False
        h, w = m.shape[:2]
        base = frames[cur_f].get("MotionVectorScale", [-w, -h])
        if not _is_finite_numeric_pair(base):
            return False
        return _pair_has_motion(m, base)

    active_uniform = [idx for idx in uniform_indices if _is_active_index(idx)]
    chosen_indices = uniform_indices
    if len(active_uniform) < min(len(pairs), MAX_MV_VERIFY_PAIRS) and len(pairs) > len(uniform_indices):
        scan_count = min(len(pairs), 64)
        scan_indices = list(dict.fromkeys(int(i) for i in np.linspace(0, len(pairs) - 1, scan_count, dtype=int)))
        active_scanned = [idx for idx in scan_indices if _is_active_index(idx)]
        if len(active_scanned) > len(active_uniform):
            if len(active_scanned) <= MAX_MV_VERIFY_PAIRS:
                chosen_indices = list(active_scanned)
            else:
                pick = np.linspace(0, len(active_scanned) - 1, MAX_MV_VERIFY_PAIRS, dtype=int)
                chosen_indices = list(dict.fromkeys(active_scanned[int(i)] for i in pick))
            # Pad with uniform samples only if fewer than MAX_MV_VERIFY_PAIRS active pairs exist
            for idx in uniform_indices:
                if len(chosen_indices) >= MAX_MV_VERIFY_PAIRS:
                    break
                if idx not in chosen_indices:
                    chosen_indices.append(idx)
            chosen_indices.sort()

    results = []
    for pair_index in chosen_indices:
        previous, current = pairs[pair_index]
        previous_signal = _read_exr_2d_signal(colors[previous], max_image_pixels)
        current_signal = _read_exr_2d_signal(colors[current], max_image_pixels)
        motion = _load_motion(current)
        if (
            previous_signal is None or current_signal is None or motion is None
            or previous_signal.ndim != 2 or current_signal.ndim != 2
        ):
            continue
        height, width = motion.shape[:2]
        base = frames[current].get("MotionVectorScale", [-width, -height])
        if not _is_finite_numeric_pair(base):
            continue
        previous_signal = resize_signal(previous_signal, (height, width))
        current_signal = resize_signal(current_signal, (height, width))
        jitter_signals = [None, None]
        if jitter_spec.get("dimension_lane") == "depth":
            depth_files = lane_files.get("depth", {})
            for position, frame in enumerate((previous, current)):
                if frame in depth_files:
                    jitter_signals[position] = _read_exr_2d_signal(depth_files[frame], max_image_pixels, color=False)
        gt_path = lane_files.get("ground_truth", {}).get(current)
        gt = _read_exr_2d_signal(gt_path, max_image_pixels) if gt_path is not None else None
        if gt is not None and (gt.ndim != 2 or not np.all(np.isfinite(gt))):
            gt = None
        jitter_signals = [
            signal if signal is not None and signal.shape == (height, width) else None
            for signal in jitter_signals
        ]
        if not all(np.all(np.isfinite(signal)) for signal in (previous_signal, current_signal, motion)):
            continue
        target = metadata.get("TargetResolution", {})
        target_size = (target.get("X", width), target.get("Y", height)) if isinstance(target, dict) else (width, height)
        if not all(isinstance(value, int) and not isinstance(value, bool) and value > 0 for value in target_size):
            target_size = (width, height)
        results.append(MotionPair(
            previous, current, previous_signal, current_signal, motion,
            (float(base[0]), float(base[1])),
            samples.get(previous, (0.0, 0.0)), samples.get(current, (0.0, 0.0)),
            "MotionVectorScale" in frames[current], target_size,
            ground_truth=resize_signal(gt, (height, width)) if gt is not None else None,
            jitter_previous=jitter_signals[0], jitter_current=jitter_signals[1],
        ))
    return results


def _verify_optical_flow(
    report: ValidationReport,
    metadata: dict[str, Any],
    sequence: str,
    lane_files: dict[str, dict[int, Path]],
    lane_specs: dict[str, dict[str, Any]],
    target_size: tuple[int, int] | None,
    max_image_pixels: int | None,
) -> dict[str, Any] | None:
    flow_lanes = {
        name: spec for name, spec in lane_specs.items()
        if spec.get("content") == "optical_flow" and name in lane_files
    }
    if not flow_lanes:
        return None
    colors = lane_files.get("color", {})
    frames = _frame_metadata_by_index(metadata)
    resets = {index for index, frame in frames.items() if frame.get("Reset") is True}
    unknown_resets = {
        index for index, frame in frames.items()
        if "Reset" in frame and not isinstance(frame["Reset"], bool)
    }
    result = []
    for name, spec in flow_lanes.items():
        evidence = []
        for index, path in sorted(lane_files[name].items()):
            tm1 = index - 1 if spec["frame_anchor"] == "midpoint" else index
            tp1, tm3 = tm1 + 2, tm1 - 2
            row: dict[str, Any] = {
                "frame": index, "path": _relative_path(Path(report.dataset), path),
                "tp1_frame": tp1, "tm1_frame": tm1, "tm3_frame": tm3,
                "status": "not_compared",
            }
            if (
                (spec["frame_anchor"] == "midpoint" and index == 0)
                or any(tm3 < reset <= tp1 for reset in resets | unknown_resets)
            ):
                evidence.append({**row, "reason": "Initial/reset OF, reset boundary, or unsupported reset metadata"})
                continue
            if target_size is None or any(source not in colors or source not in frames for source in (tp1, tm1, tm3)):
                evidence.append({**row, "reason": "Missing TP1/TM1/TM3 colour, metadata, or target dimensions"})
                continue
            flow = _read_exr_motion_field(path, max_image_pixels)
            if flow is None:
                evidence.append({**row, "reason": "OF could not be decoded as an R/G field"})
                continue
            try:
                signals = []
                for source in (tp1, tm1, tm3):
                    rgb = read_exr_rgb(colors[source], max_pixels=max_image_pixels)
                    signals.append(np.stack([
                        resize_signal(rgb[..., channel], flow.shape[:2]) for channel in range(3)
                    ], axis=-1))
                scale = optical_flow_pixel_scale(spec["units"], flow.shape[:2], target_size)
                comparison = compare_optical_flow_pairs(
                    *signals, flow * np.asarray(scale), direction=spec["direction"],
                )
            except (ExrReadError, ValueError) as error:
                evidence.append({**row, "reason": str(error)})
                continue
            row.update(comparison)
            evidence.append(row)
            if comparison["status"] == "warning":
                _finding(
                    report, "warning", "optical_flow.older_pair_better",
                    "OF warp has higher PSNR for TP1/TM3 than for the expected TP1/TM1 colour pair.",
                    "Inspect OF frame assignment and colour-history synchronization; this PSNR comparison "
                    "is a warning, not proof of a barrier bug. Do not relabel or rescale captured OF to hide it.",
                    sequence=sequence, frame=index, path=row["path"], observed={
                        **row, "units": spec["units"], "direction": spec["direction"],
                    }, expected="PSNR(TP1/TM3) <= PSNR(TP1/TM1)",
                )
        result.append({
            "name": name, "units": spec["units"], "direction": spec["direction"],
            "frame_anchor": spec["frame_anchor"], "frame_count": len(lane_files[name]),
            "compared_frames": sum(row["status"] != "not_compared" for row in evidence),
            "warning_frames": [row["frame"] for row in evidence if row["status"] == "warning"],
            "evidence": evidence,
        })
        not_compared = [row for row in evidence if row["status"] == "not_compared"]
        if not_compared or not evidence:
            _finding(
                report, "info", "optical_flow.not_compared",
                "Some optical-flow fields could not be compared with both colour references.",
                "See the per-frame reasons; unavailable comparisons do not confirm or refute stale history.",
                sequence=sequence, observed={"lane": name, "frames": not_compared},
                expected="available TP1, TM1 and TM3 references outside reset boundaries",
            )
    return {"lanes": result}


def _verify_jitter_authenticity(
    report: ValidationReport,
    dataset_root: Path,
    sequence: str,
    metadata: dict[str, Any],
    metadata_path: Path,
    frame_numbers: list[int],
    jitter_spec: dict[str, Any],
    lane_indexed_files: dict[str, dict[int, Path]],
    render_dimensions: dict[str, int] | None,
    max_image_pixels: int | None,
    motion_pairs: list[MotionPair],
    motion_resolution: dict[str, Any],
) -> dict[str, Any] | None:
    if not jitter_spec:
        return None

    relative_metadata_path = _relative_path(dataset_root, metadata_path)
    selected_frames = _frames_for_cadence(
        frame_numbers,
        jitter_spec.get("cadence", "all"),
    )
    samples = _extract_metadata_jitter_samples(
        metadata,
        report.scale,
        selected_frames,
        render_dimensions,
        jitter_spec,
    )
    sample_by_frame = {f: (jx, jy) for f, jx, jy in samples}
    has_nonzero_metadata_jitter = any(
        abs(jx) > 1e-6 or abs(jy) > 1e-6 for _, jx, jy in samples
    )
    all_zero_metadata_jitter = bool(samples) and not has_nonzero_metadata_jitter

    naming_claims_unjittered = bool(
        UNJITTERED_NAME_PATTERN.search(dataset_root.name)
        or UNJITTERED_NAME_PATTERN.search(sequence)
        or metadata.get("UnjitteredSrcColor_Exported") is True
    )
    jitter_mode = report.jitter_mode

    declared_state = "jittered"
    if (naming_claims_unjittered or jitter_mode == "unjittered") and has_nonzero_metadata_jitter:
        declared_state = "conflict"
        _finding(
            report,
            "error",
            "jitter.declaration.conflict",
            "Dataset is labeled or requested as unjittered, but sequence metadata contains non-zero jitter offsets.",
            "Export zero jitter offsets for unjittered captures or remove the unjittered label/mode.",
            sequence=sequence,
            path=relative_metadata_path,
            observed={
                "jitter_mode": jitter_mode,
                "naming_claims_unjittered": naming_claims_unjittered,
                "non_zero_jitter_frames": sum(
                    1 for _, jx, jy in samples if abs(jx) > 1e-6 or abs(jy) > 1e-6
                ),
            },
            expected="zero jitter offsets when unjittered is declared",
        )
    elif (
        all_zero_metadata_jitter
        and jitter_mode == "jittered"
    ):
        declared_state = "conflict"
        _finding(
            report,
            "error",
            "jitter.declaration.conflict",
            "Dataset metadata or jitter mode expects camera jitter, but all per-frame jitter offsets are zero.",
            "Export the per-frame camera jitter offsets used during rendering or validate with --jitter-mode unjittered.",
            sequence=sequence,
            path=relative_metadata_path,
            observed={
                "jitter_mode": jitter_mode,
                "non_zero_jitter_frames": 0,
            },
            expected="non-zero per-frame jitter offsets for a jittered sequence",
        )
    elif jitter_mode == "unjittered" or naming_claims_unjittered or all_zero_metadata_jitter:
        declared_state = "unjittered"

    motion_multiplier = list(motion_resolution["value"])
    assumed_axes = []
    if motion_pairs and all(pair.explicit_scale for pair in motion_pairs):
        for axis, name in enumerate("xy"):
            if not motion_resolution["confirmed_axes"][name]:
                motion_multiplier[axis] = 1.0
                assumed_axes.append(name)
    motion_scale_evidence = {}
    if assumed_axes:
        motion_scale_evidence = {
            "assumed_motion_scale_axes": assumed_axes,
            "motion_scale_multiplier": motion_multiplier,
        }
        _finding(
            report, "warning", "jitter.motion_scale.declared",
            "Jitter authenticity assumes the declared MotionVectorScale on unresolved motion axes.",
            "Verify the declared motion scale; this inference does not independently confirm the motion convention.",
            sequence=sequence, path=relative_metadata_path,
            observed=motion_scale_evidence,
            expected="independently confirmed motion axes or an explicitly declared scale assumption",
        )

    pair_shifts: list[tuple[float, float]] = []
    meta_deltas: list[tuple[float, float]] = []
    for pair in motion_pairs[:MAX_JITTER_VERIFY_PAIRS]:
        previous = pair.jitter_previous if pair.jitter_previous is not None else pair.previous
        current = pair.jitter_current if pair.jitter_current is not None else pair.current
        scaled = pair.motion * np.asarray(pair.base_scale) * motion_multiplier
        if metadata.get("MotionVectorsJitterCancellation") is True:
            scaled = scaled - (np.asarray(pair.current_jitter) - pair.previous_jitter)
        shift = _estimate_pair_subpixel_shift(previous, current, scaled)
        if shift is None:
            continue
        pair_shifts.append(shift)
        if pair.previous_frame in sample_by_frame and pair.current_frame in sample_by_frame:
            j0 = sample_by_frame[pair.previous_frame]
            j1 = sample_by_frame[pair.current_frame]
            meta_deltas.append((j1[0] - j0[0], j1[1] - j0[1]))

    observed_pixel_state = "inconclusive"
    median_step_pixels: float | None = None
    sign_flip_rate: float | None = None
    metadata_correlation: float | None = None

    if len(pair_shifts) >= 3:
        magnitudes = [math.hypot(dx, dy) for dx, dy in pair_shifts]
        median_step_pixels = float(np.median(magnitudes))
        flips = sum(
            1
            for (dx0, dy0), (dx1, dy1) in zip(pair_shifts, pair_shifts[1:])
            if (dx0 * dx1 < -1e-6) or (dy0 * dy1 < -1e-6)
        )
        sign_flip_rate = float(flips / (len(pair_shifts) - 1))

        if len(meta_deltas) == len(pair_shifts) and has_nonzero_metadata_jitter:
            obs_vec = np.asarray(pair_shifts, dtype=np.float64).reshape(-1)
            meta_vec = np.asarray(meta_deltas, dtype=np.float64).reshape(-1)
            if float(np.std(obs_vec)) > 1e-6 and float(np.std(meta_vec)) > 1e-6:
                metadata_correlation = float(abs(np.corrcoef(obs_vec, meta_vec)[0, 1]))

        if median_step_pixels >= 0.08 and sign_flip_rate >= 0.5:
            observed_pixel_state = "jittered"
        elif median_step_pixels < 0.03:
            observed_pixel_state = "unjittered"
            if has_nonzero_metadata_jitter and any(
                float(np.max(np.abs(pair.motion * np.asarray(pair.base_scale)))) >= 0.15
                for pair in motion_pairs
            ) and metadata.get("MotionVectorsJitterCancellation") is not True:
                observed_pixel_state = "inconclusive"

    claims_unjittered = (
        declared_state == "unjittered"
        or all_zero_metadata_jitter
        or naming_claims_unjittered
        or jitter_mode == "unjittered"
    )
    compensation_supported = bool(assumed_axes) or motion_compensation_supported(motion_pairs, motion_resolution)
    if not compensation_supported:
        observed_pixel_state = "inconclusive"
    claims_jittered = (
        declared_state == "jittered"
        or has_nonzero_metadata_jitter
        or jitter_mode == "jittered"
    )

    if claims_unjittered and observed_pixel_state == "jittered":
        _finding(
            report,
            "error",
            "jitter.unjittered_claim.actually_jittered",
            "Dataset is declared or configured as unjittered, but pixel-domain analysis detected sub-pixel camera jitter oscillation.",
            "Disable camera jitter during capture for an unjittered dataset, or export the true per-frame jitter offsets in sequence metadata.",
            sequence=sequence,
            path=relative_metadata_path,
            observed={
                "declared_state": declared_state,
                "observed_pixel_state": observed_pixel_state,
                "median_step_pixels": round(median_step_pixels or 0.0, 4),
                "sign_flip_rate": round(sign_flip_rate or 0.0, 4),
                "sampled_frame_pairs": len(pair_shifts),
                **motion_scale_evidence,
            },
            expected={
                "observed_pixel_state": "unjittered",
                "median_step_pixels": "< 0.03",
            },
        )
    elif claims_jittered and observed_pixel_state == "unjittered":
        _finding(
            report,
            "error",
            "jitter.jittered_claim.actually_unjittered",
            "Dataset requires or declares camera jitter, but pixel-domain frames are static/unjittered.",
            "Enable sub-pixel camera jitter when capturing replay inputs and export matching per-frame jitter metadata.",
            sequence=sequence,
            path=relative_metadata_path,
            observed={
                "declared_state": declared_state,
                "observed_pixel_state": observed_pixel_state,
                "median_step_pixels": round(median_step_pixels or 0.0, 4),
                "sign_flip_rate": round(sign_flip_rate or 0.0, 4),
                "sampled_frame_pairs": len(pair_shifts),
                **motion_scale_evidence,
            },
            expected={
                "observed_pixel_state": "jittered",
                "median_step_pixels": ">= 0.08",
                "sign_flip_rate": ">= 0.5",
            },
        )

    result = {
        "declared_state": declared_state,
        "observed_pixel_state": observed_pixel_state,
        "median_step_pixels": median_step_pixels,
        "sign_flip_rate": sign_flip_rate,
        "metadata_correlation": metadata_correlation,
        "sampled_frame_pairs": len(pair_shifts),
        **motion_scale_evidence,
    }
    if not compensation_supported:
        result["inconclusive_reason"] = "Active motion axes were not resolved; a guessed warp cannot establish jitter authenticity."
    return result


def _verify_depth_convention(
    report: ValidationReport,
    metadata: dict[str, Any],
    metadata_path: Path,
    sequence: str,
    lane_files: dict[str, dict[int, Path]],
    jitter_spec: dict[str, Any],
    max_image_pixels: int | None,
    motion_resolution: dict[str, Any],
    motion_supported: bool,
    jitter_scale: tuple[float, float] = (1.0, 1.0),
    cancellation_override: bool | None = None,
) -> dict[str, Any]:
    declared = metadata.get("ReverseZ")
    if not isinstance(declared, bool):
        missing = "ReverseZ" not in metadata
        _finding(
            report, "warning" if missing else "error",
            "depth.reverse_z.missing" if missing else "depth.reverse_z.invalid",
            "ReverseZ must explicitly declare the capture depth convention as a boolean.",
            "Export ReverseZ=false for standard Z or ReverseZ=true for reversed Z.",
            sequence=sequence, path=_relative_path(Path(report.dataset), metadata_path),
            observed=declared, expected="boolean ReverseZ declaration",
        )
    depth_files = lane_files.get("depth", {})
    motion_files = lane_files.get("motion", {})
    frames = _frame_metadata_by_index(metadata)
    cadence_name = jitter_spec.get("cadence", "all")
    cadence_step = 2 if cadence_name == "even" else 1
    active_frames = [frames[index] for index in _frames_for_cadence(sorted(frames), cadence_name)]
    reference = projection_reference(metadata, active_frames)
    effective_metadata = {
        **metadata,
        "ViewProjectionColumnMajor": reference.get("column_major", metadata.get("ViewProjectionColumnMajor", False)),
    }
    if cancellation_override is not None:
        effective_metadata["MotionVectorsJitterCancellation"] = cancellation_override
    selected = _frames_for_cadence(
        sorted(set(depth_files) & set(motion_files) & set(frames)),
        cadence_name,
    )
    evidence = []
    pairs = [
        (previous, current) for previous, current in zip(selected, selected[1:])
        if current - previous == cadence_step and not frames[current].get("Reset", False)
    ]
    pair_indices = np.linspace(0, len(pairs) - 1, min(len(pairs), MAX_DEPTH_VERIFY_PAIRS), dtype=int)
    for pair_index in pair_indices:
        previous, current = pairs[pair_index]
        if not motion_supported:
            evidence.append({"frame": current, "observed_reverse_z": None,
                             "reason": "Active motion axes have no independently resolved convention"})
            continue
        if "MotionVectorScale" in frames[current] and not _is_finite_numeric_pair(frames[current]["MotionVectorScale"]):
            evidence.append({"frame": current, "observed_reverse_z": None,
                             "reason": "No finite motion-vector scale reference"})
            continue
        if "ViewProjection" not in frames[previous] or "ViewProjection" not in frames[current]:
            evidence.append({"frame": current, "observed_reverse_z": None,
                             "reason": "No ViewProjection reference is available"})
            continue
        depth = _read_exr_2d_signal(depth_files[current], max_image_pixels, color=False)
        motion = _read_exr_motion_field(motion_files[current], max_image_pixels)
        if depth is None or motion is None:
            evidence.append({"frame": current, "observed_reverse_z": None,
                             "reason": "Depth or motion EXR could not be decoded for verification"})
            continue
        jitter = {
            index: (x * jitter_scale[0], y * jitter_scale[1])
            for index, x, y in _extract_metadata_jitter_samples(
                metadata, report.scale, [previous, current],
                {"width": depth.shape[1], "height": depth.shape[0]}, jitter_spec,
            )
        }
        pair = depth_motion_evidence(
            effective_metadata, frames[previous], frames[current], depth, motion,
            jitter.get(previous, (0.0, 0.0)), jitter.get(current, (0.0, 0.0)),
            motion_scale_multiplier=tuple(motion_resolution["value"]),
        )
        evidence.append({"frame": current, **pair})
    conclusive = [pair["observed_reverse_z"] for pair in evidence
                  if pair["observed_reverse_z"] is not None]
    observed = (
        conclusive[0]
        if len(conclusive) >= MIN_DEPTH_VERIFY_PAIRS and len(set(conclusive)) == 1
        else None
    )
    viewproj_reverse_z = reference["viewproj_reverse_z"]
    if observed is None or viewproj_reverse_z is None or not isinstance(declared, bool):
        status = "inconclusive"
    elif observed != declared:
        status = "declaration_mismatch"
    elif viewproj_reverse_z != observed:
        status = "viewproj_mismatch_flip_resolvable"
    else:
        status = "match"
    result = {
        "status": status, "declared_reverse_z": declared,
        "observed_reverse_z": observed, "observed_depth_reverse_z": observed,
        "viewproj_reverse_z": viewproj_reverse_z,
        "depth_matches_viewproj": observed == viewproj_reverse_z if observed is not None else None,
        "projection_reference": reference,
        "sampled_frame_pairs": len(evidence), "evidence": evidence,
    }
    if status == "declaration_mismatch":
        target_z = bool(viewproj_reverse_z) if isinstance(viewproj_reverse_z, bool) else bool(observed)
        need_flip = bool(observed != target_z) if isinstance(observed, bool) else False
        _finding(
            report, "error", "depth.reverse_z.mismatch",
            "The declared ReverseZ convention contradicts depth/motion reprojection evidence.",
            (
                f"Correct the capture ReverseZ declaration or replay with ReverseZ={str(target_z).lower()} "
                f"and FlipDepth={str(need_flip).lower()}."
            ),
            sequence=sequence, path=_relative_path(Path(report.dataset), metadata_path),
            observed=result, expected={"ReverseZ": target_z, "FlipDepth": need_flip},
        )
    elif status == "viewproj_mismatch_flip_resolvable":
        _finding(
            report, "error", "depth.viewproj_convention.mismatch",
            "Stored depth and the declared ReverseZ agree, but ViewProjection uses the opposite Z convention.",
            (
                f"Replay with FlipDepth=true and ReverseZ={str(bool(viewproj_reverse_z)).lower()} to flip EXR depth "
                "pixels and align the SDK depth-inverted flag with ViewProjection; leave the source metadata unchanged."
            ),
            sequence=sequence, path=_relative_path(Path(report.dataset), metadata_path),
            observed=result, expected={"FlipDepth": True, "ReverseZ": bool(viewproj_reverse_z)},
        )
    elif status == "inconclusive":
        _finding(
            report, "warning", "depth.reverse_z.inconclusive",
            "The depth convention could not be established from independent geometric evidence.",
            "Provide unjittered perspective ViewProjection, camera planes and backward motion "
            "for translating-camera frames; do not infer ReverseZ from the depth histogram.",
            sequence=sequence, path=_relative_path(Path(report.dataset), metadata_path),
            observed=result, expected="at least two consistent, unambiguous geometric comparisons",
        )
        if isinstance(declared, bool) and viewproj_reverse_z is not None and declared != viewproj_reverse_z:
            _finding(
                report, "warning", "depth.viewproj_declaration.mismatch",
                "ViewProjection uses the opposite Z convention to the declaration; stored depth remains unproven.",
                (
                    f"Compare FlipDepth=true and false with ReverseZ={str(bool(viewproj_reverse_z)).lower()} "
                    "without modifying the source dataset."
                ),
                sequence=sequence, path=_relative_path(Path(report.dataset), metadata_path),
                observed={"declared_reverse_z": declared, "viewproj_reverse_z": viewproj_reverse_z},
                expected="depth pixels, declaration and ViewProjection must agree after any replay override",
            )
    return result


def _resolve_depth_parameters(
    depth_verification: dict[str, Any],
) -> tuple[dict[str, Any], dict[str, Any]]:
    declared_z = depth_verification["declared_reverse_z"]
    observed_z = depth_verification["observed_depth_reverse_z"]
    vp_z = depth_verification["viewproj_reverse_z"]
    status = depth_verification["status"]

    if status == "match":
        reverse_z_param = {
            "status": "confirmed",
            "value": bool(declared_z),
            "candidates": [bool(declared_z)],
            "reason": status,
        }
        flip_param = {
            "status": "confirmed",
            "value": False,
            "candidates": [False],
            "reason": status,
        }
    elif status == "viewproj_mismatch_flip_resolvable":
        reverse_z_param = {
            "status": "confirmed",
            "value": bool(vp_z),
            "candidates": [bool(vp_z)],
            "reason": status,
        }
        flip_param = {
            "status": "confirmed",
            "value": True,
            "candidates": [True],
            "reason": status,
        }
    elif status == "declaration_mismatch":
        target_z = bool(vp_z) if isinstance(vp_z, bool) else bool(observed_z)
        need_flip = bool(observed_z != target_z) if isinstance(observed_z, bool) else False
        reverse_z_param = {
            "status": "confirmed",
            "value": target_z,
            "candidates": [target_z],
            "reason": status,
        }
        flip_param = {
            "status": "confirmed",
            "value": need_flip,
            "candidates": [need_flip],
            "reason": status,
        }
    elif isinstance(observed_z, bool):
        target_z = bool(vp_z) if isinstance(vp_z, bool) else bool(observed_z)
        need_flip = bool(observed_z != target_z)
        reverse_z_param = {
            "status": "confirmed",
            "value": target_z,
            "candidates": [target_z],
            "reason": status,
        }
        flip_param = {
            "status": "confirmed",
            "value": need_flip,
            "candidates": [need_flip],
            "reason": status,
        }
    else:
        rev_val = vp_z if isinstance(vp_z, bool) else (declared_z if isinstance(declared_z, bool) else None)
        reverse_z_param = {
            "status": "inconclusive",
            "value": rev_val,
            "candidates": [rev_val],
            "reason": status,
        }
        if isinstance(vp_z, bool):
            flip = bool(declared_z != vp_z) if isinstance(declared_z, bool) else False
            flip_candidates = [flip, not flip]
        else:
            flip = False
            flip_candidates = [False]
        flip_param = {
            "status": "inconclusive",
            "value": flip,
            "candidates": flip_candidates,
            "reason": status,
        }
    return reverse_z_param, flip_param


def _validate_exposure(
    report: ValidationReport,
    metadata: dict[str, Any],
    sequence: str,
    metadata_path: Path,
    frame_numbers: list[int],
    exposure_spec: dict[str, Any],
    exposure_override: float | None,
) -> dict[str, Any] | None:
    if report.use_case not in exposure_spec.get("required_use_cases", []):
        return None

    relative_metadata_path = _relative_path(Path(report.dataset), metadata_path)
    metadata_by_frame = _frame_metadata_by_index(metadata)
    selected_frames = _frames_for_cadence(
        frame_numbers,
        exposure_spec.get("cadence", "all"),
    )

    field_name = exposure_spec.get("field", "Exposure")
    values: list[float] = []
    minimum_exclusive = exposure_spec.get("minimum_exclusive")
    minimum_inclusive = exposure_spec.get("minimum_inclusive")
    warning_minimum_exclusive = exposure_spec.get("warning_minimum_exclusive")
    warning_maximum = exposure_spec.get("warning_maximum")

    if exposure_override is not None:
        config_path = _relative_path(Path(report.dataset), Path(report.dataset) / "config.json")
        if minimum_exclusive is not None and exposure_override <= float(minimum_exclusive):
            _finding(
                report,
                "error",
                "exposure.override.non_positive",
                "Dataset config Exposure does not satisfy the profile's positive-value requirement.",
                "Set config.json Exposure to the positive value used by the presentation tonemapper.",
                sequence=sequence,
                path=config_path,
                observed=exposure_override,
                expected=f"finite scalar greater than {float(minimum_exclusive)}",
            )
        elif minimum_inclusive is not None and exposure_override < float(minimum_inclusive):
            _finding(
                report,
                "error",
                "exposure.override.out_of_range",
                "Dataset config Exposure is below the profile range.",
                "Verify the config.json Exposure representation.",
                sequence=sequence,
                path=config_path,
                observed=exposure_override,
                expected={"minimum": float(minimum_inclusive)},
            )
        if warning_maximum is not None and exposure_override > float(warning_maximum):
            _finding(
                report,
                "warning",
                "exposure.override.implausible",
                "Dataset config Exposure is above the profile's diagnostic threshold.",
                "Verify that config.json Exposure is stored in linear scalar form rather than log exposure.",
                sequence=sequence,
                path=config_path,
                observed=exposure_override,
                expected={"maximum_recommended": float(warning_maximum)},
            )
        return {
            "frame_count": len(selected_frames),
            "minimum": exposure_override,
            "maximum": exposure_override,
        }

    for frame_number in selected_frames:
        frame_metadata = metadata_by_frame.get(frame_number)
        if frame_metadata is None:
            continue
        if field_name not in frame_metadata:
            _finding(
                report,
                "error",
                "exposure.missing",
                "Frame metadata does not contain the required scalar exposure.",
                "Export the exposure used for tonemapping this frame.",
                sequence=sequence,
                frame=frame_number,
                path=relative_metadata_path,
                observed=None,
                expected=field_name,
            )
            continue
        value = frame_metadata[field_name]
        if not isinstance(value, (int, float)) or isinstance(value, bool):
            _finding(
                report,
                "error",
                "exposure.invalid",
                "Frame exposure is not a numeric scalar.",
                "Store exposure as one finite numeric value per frame.",
                sequence=sequence,
                frame=frame_number,
                path=relative_metadata_path,
                observed=value,
                expected="numeric scalar",
            )
            continue
        exposure = float(value)
        if not math.isfinite(exposure):
            _finding(
                report,
                "error",
                "exposure.non_finite",
                "Frame exposure is NaN or infinite.",
                "Fix exposure capture and recapture the affected frame.",
                sequence=sequence,
                frame=frame_number,
                path=relative_metadata_path,
                observed=exposure,
                expected="finite scalar",
            )
            continue
        values.append(exposure)

        if minimum_exclusive is not None and exposure <= float(minimum_exclusive):
            threshold = float(minimum_exclusive)
            _finding(
                report,
                "error",
                "exposure.non_positive",
                "Frame exposure does not satisfy the profile's positive-value requirement.",
                "Provide the positive exposure used by the presentation tonemapper.",
                sequence=sequence,
                frame=frame_number,
                path=relative_metadata_path,
                observed=exposure,
                expected=f"finite scalar greater than {threshold}",
            )
        elif warning_minimum_exclusive is not None and exposure <= float(warning_minimum_exclusive):
            threshold = float(warning_minimum_exclusive)
            _finding(
                report,
                "warning",
                "exposure.non_positive",
                "Frame exposure is non-positive; NFRU replay uses the default Exposure=e^2 (~7.389056) override.",
                "Export the positive scalar exposure used for Reinhard tonemapping, or rely on the replay Exposure=e^2 override.",
                sequence=sequence,
                frame=frame_number,
                path=relative_metadata_path,
                observed=exposure,
                expected=f"finite scalar greater than {threshold}",
            )
        elif minimum_inclusive is not None and exposure < float(minimum_inclusive):
            threshold = float(minimum_inclusive)
            _finding(
                report,
                "error",
                "exposure.out_of_range",
                "Frame exposure is below the profile range.",
                "Verify the exposure representation and recapture the affected frame.",
                sequence=sequence,
                frame=frame_number,
                path=relative_metadata_path,
                observed=exposure,
                expected={"minimum": threshold},
            )

        if warning_maximum is not None and exposure > float(warning_maximum):
            _finding(
                report,
                "warning",
                "exposure.implausible",
                "Frame exposure is above the profile's diagnostic threshold.",
                "Verify that exposure is stored in linear scalar form rather than log exposure.",
                sequence=sequence,
                frame=frame_number,
                path=relative_metadata_path,
                observed=exposure,
                expected={"maximum_recommended": float(warning_maximum)},
            )

    return {
        "frame_count": len(values),
        "minimum": min(values) if values else None,
        "maximum": max(values) if values else None,
    }


def _validate_sequence(
    report: ValidationReport,
    profile: dict[str, Any],
    metadata_path: Path,
    max_image_pixels: int | None,
    exposure_override: float | None,
    *,
    prediction_dir: Path | None = None,
    expected_frames_spec: int | str | Sequence[int] | None = None,
    artifacts_dir: Path | None = None,
    artifact_base_dir: Path | None = None,
) -> None:
    dataset_root = Path(report.dataset)
    sequence = metadata_path.stem
    relative_metadata_path = _relative_path(dataset_root, metadata_path)
    try:
        metadata = json.loads(metadata_path.read_text(encoding="utf-8"))
    except UnicodeDecodeError as error:
        report.complete_scan = False
        _finding(
            report,
            "error",
            "metadata.encoding.invalid",
            "Sequence metadata is not valid UTF-8.",
            "Rewrite or regenerate the sequence metadata as UTF-8 JSON.",
            sequence=sequence,
            path=relative_metadata_path,
            observed={"encoding": "utf-8", "byte_offset": error.start},
            expected="valid UTF-8 JSON",
        )
        return
    except OSError as error:
        report.complete_scan = False
        _finding(
            report,
            "error",
            "metadata.unreadable",
            "Sequence metadata cannot be read.",
            "Restore file permissions or replace the damaged metadata file.",
            sequence=sequence,
            path=relative_metadata_path,
            observed=str(error),
            expected="readable UTF-8 JSON",
        )
        return
    except json.JSONDecodeError as error:
        report.complete_scan = False
        _finding(
            report,
            "error",
            "metadata.json.invalid",
            "Sequence metadata is not valid JSON.",
            "Fix the JSON syntax or regenerate the sequence metadata.",
            sequence=sequence,
            path=relative_metadata_path,
            observed=f"line {error.lineno}, column {error.colno}: {error.msg}",
            expected="valid JSON object",
        )
        return

    if not isinstance(metadata, dict):
        report.complete_scan = False
        _finding(
            report,
            "error",
            "metadata.root.invalid",
            "Sequence metadata root is not an object.",
            "Write the sequence metadata as a JSON object.",
            sequence=sequence,
            path=relative_metadata_path,
            observed=type(metadata).__name__,
            expected="object",
        )
        return

    pending_values = [("$", metadata)]
    while pending_values:
        field_path, value = pending_values.pop()
        if isinstance(value, dict):
            for key, item in reversed(value.items()):
                # Per-frame motion scales already have checked float32 conversion and diagnostics.
                if key != "MotionVectorScale" or not field_path.startswith("$.Frames["):
                    pending_values.append((f"{field_path}.{key}", item))
        elif isinstance(value, list):
            for index in range(len(value) - 1, -1, -1):
                pending_values.append((f"{field_path}[{index}]", value[index]))
        elif (
            isinstance(value, (int, float))
            and not isinstance(value, bool)
            and not (isinstance(value, float) and math.isnan(value))
            and not _is_finite_float32(value)
        ):
            report.complete_scan = False
            _finding(
                report, "error", "metadata.number.out_of_range",
                "A metadata number exceeds the sample runtime's floating-point range.",
                "Export finite numeric metadata within the supported float32 range.",
                sequence=sequence, path=relative_metadata_path,
                observed={"field": field_path, "value": value}, expected="representable finite float32 input",
            )
            return

    metadata_spec = profile["metadata"]
    required_top_level = list(metadata_spec["required_top_level"])
    required_frame = list(metadata_spec.get("required_frame", []))
    if exposure_override is not None:
        exposure_field = profile.get("exposure", {}).get("field", "Exposure")
        required_frame = [
            field_name for field_name in required_frame if field_name != exposure_field
        ]
    if metadata_spec.get("camera_planes") == "versioned_or_legacy":
        if "Version" in metadata:
            required_frame.extend(("CameraNearPlane", "CameraFarPlane"))
        else:
            required_top_level.extend(("NearPlane", "FarPlane"))

    for key in required_top_level:
        if key not in metadata:
            _finding(
                report,
                "error",
                "metadata.field.missing",
                f"Required top-level metadata field {key!r} is missing.",
                f"Add {key!r} to the sequence metadata using the selected profile contract.",
                sequence=sequence,
                path=relative_metadata_path,
                observed=None,
                expected=key,
            )

    depth_infinite: bool | None = None
    if "DepthInfinite" in metadata:
        raw_depth_infinite = metadata["DepthInfinite"]
        if isinstance(raw_depth_infinite, bool):
            depth_infinite = raw_depth_infinite
        else:
            _finding(
                report,
                "error",
                "metadata.depth_infinite.invalid",
                "DepthInfinite must be boolean when present.",
                "Export true for an infinite far plane, or false for a finite far plane.",
                sequence=sequence,
                path=relative_metadata_path,
                observed=raw_depth_infinite,
                expected="boolean (legacy default: inferred from negative far plane)",
            )

    _validate_camera_planes(
        report,
        metadata,
        required_top_level,
        metadata_path,
        sequence,
        None,
        depth_infinite=depth_infinite,
    )
    frame_numbers = _metadata_frame_numbers(report, metadata, metadata_path, sequence)
    parsed_expected_frames = _parse_expected_frames_spec(
        expected_frames_spec, last_frame=max(frame_numbers, default=-1),
    )
    _validate_required_frame_fields(
        report,
        metadata,
        metadata_path,
        sequence,
        required_frame,
        depth_infinite=depth_infinite,
    )
    validated_target_resolution = _validate_target_resolution(
        report,
        metadata,
        metadata_path,
        sequence,
    )
    lane_reports = []
    lane_indexed_files: dict[str, dict[int, Path]] = {}
    lanes_to_check = (
        {"prediction": profile["lanes"]["prediction"]}
        if prediction_dir is not None and "prediction" in profile["lanes"]
        else dict(profile["lanes"])
    )
    if prediction_dir is None:
        methods = lanes_to_check.pop("optical_flow_methods", None)
        if methods is not None:
            for template in methods["paths"]:
                for directory in sorted(dataset_root.glob(template.format(sequence=sequence, scale=report.scale))):
                    if directory.is_dir():
                        lanes_to_check[f"optical_flow:{directory.parent.name}"] = {
                            **methods, "paths": [_relative_path(dataset_root, directory)],
                        }
    for lane_name, configured_lane_spec in lanes_to_check.items():
        lane_spec = {
            **profile.get("lane_defaults", {}),
            **configured_lane_spec,
        }
        is_external_prediction = lane_name == "prediction" and prediction_dir is not None
        required = is_external_prediction or is_lane_required(lane_spec, report.use_case)
        recommended = report.use_case in lane_spec.get("recommended_use_cases", [])
        if is_external_prediction:
            lane_directory = prediction_dir if prediction_dir.is_dir() else None
        else:
            lane_directory = _resolve_lane_directory(
                dataset_root,
                lane_spec["paths"],
                sequence,
                report.scale,
            )
        if lane_directory is None:
            if required:
                _finding(
                    report,
                    "error",
                    f"lane.{lane_name}.missing",
                    f"Required {lane_name} lane is missing.",
                    f"Capture or restore the {lane_name} files at one of the profile-supported paths.",
                    sequence=sequence,
                    path=str(prediction_dir) if is_external_prediction else None,
                    observed=str(prediction_dir) if is_external_prediction else None,
                    expected=(
                        str(prediction_dir)
                        if is_external_prediction
                        else [
                            path.format(sequence=sequence, scale=report.scale)
                            for path in lane_spec["paths"]
                        ]
                    ),
                )
            elif recommended:
                _finding(
                    report,
                    "warning",
                    f"lane.{lane_name}.recommended_missing",
                    f"Recommended {lane_name} lane is missing for the selected use case.",
                    f"Capture or generate the {lane_name} files to enable complete diagnostics.",
                    sequence=sequence,
                    path=None,
                    observed=None,
                    expected=[
                        path.format(sequence=sequence, scale=report.scale) for path in lane_spec["paths"]
                    ],
                )
            continue

        indexed = _indexed_exr_files(
            report,
            dataset_root,
            lane_directory,
            sequence,
            lane_name,
            allow_external=is_external_prediction,
        )
        lane_indexed_files[lane_name] = indexed
        actual_frames = sorted(indexed)
        if required and not actual_frames:
            _finding(
                report,
                "error",
                f"lane.{lane_name}.empty",
                f"Required {lane_name} lane contains no numeric EXR frames.",
                f"Restore the {lane_name} frame files for sequence {sequence}.",
                sequence=sequence,
                path=_relative_path(dataset_root, lane_directory),
                observed=0,
                expected="one or more frames",
            )

        accepted_cadences = lane_spec.get(
            "accepted_cadences",
            [lane_spec.get("cadence", "all")],
        )
        if lane_name == "prediction":
            expected_frames_by_cadence = {
                cadence: _expected_prediction_frames(
                    frame_numbers,
                    metadata,
                    cadence,
                    parsed_expected_frames,
                )
                for cadence in accepted_cadences
            }
            if len(expected_frames_by_cadence) == 1:
                report.expected_frames = next(iter(expected_frames_by_cadence.values()))
        else:
            expected_frames_by_cadence = {
                cadence: _frames_for_cadence(frame_numbers, cadence)
                for cadence in accepted_cadences
            }
        if lane_spec.get("content") == "optical_flow":
            allowed_frames = set(next(iter(expected_frames_by_cadence.values())))
            if lane_spec["frame_anchor"] == "midpoint":
                allowed_frames.add(0)
            matched_cadence = lane_spec["cadence"] if set(actual_frames) <= allowed_frames else None
        else:
            matched_cadence = next(
                (
                    cadence
                    for cadence, expected_frames in expected_frames_by_cadence.items()
                    if actual_frames == expected_frames
                ),
                None,
            )
        mode = report.check_mode
        should_emit_alignment = mode in ("all", "spec-check") or (
            mode == "jitter" and lane_name == "color"
        ) or (
            mode == "exposure" and lane_name == "color"
        ) or (
            mode == "motion" and lane_name == "motion"
        ) or (
            mode == "depth" and lane_name == "depth"
        ) or (
            mode == "optical-flow" and lane_spec.get("content") == "optical_flow"
        )
        if should_emit_alignment and actual_frames and frame_numbers and matched_cadence is None:
            closest_expected_frames = min(
                expected_frames_by_cadence.values(),
                key=lambda candidate: len(set(actual_frames) ^ set(candidate)),
            )
            affected_frames = sorted(set(actual_frames) ^ set(closest_expected_frames))
            expected_frames: Any
            if len(expected_frames_by_cadence) == 1:
                expected_frames = next(iter(expected_frames_by_cadence.values()))
            else:
                expected_frames = expected_frames_by_cadence
            _finding(
                report,
                "error",
                f"lane.{lane_name}.frame_alignment",
                f"{lane_name} frames do not match the profile timeline.",
                f"Recapture or restore {lane_name} so its numeric frames follow the selected profile cadence.",
                sequence=sequence,
                frame=affected_frames[0] if affected_frames else None,
                path=_relative_path(dataset_root, lane_directory),
                observed=actual_frames,
                expected=expected_frames,
            )

        should_scan_exrs = (
            prediction_dir is not None
            or mode in ("all", "spec-check")
            or (mode == "motion" and lane_name == "motion")
            or (mode == "depth" and lane_name == "depth")
            or (mode == "optical-flow" and lane_spec.get("content") == "optical_flow")
        )
        if should_scan_exrs:
            report.files_scanned += len(indexed)
            exr_report = _validate_exr_files(
                report,
                dataset_root,
                sequence,
                lane_name,
                lane_spec,
                indexed,
                MAX_IMAGE_PIXELS if lane_spec.get("content") == "optical_flow" and max_image_pixels is None else max_image_pixels,
            )
        else:
            quick_dims = _quick_lane_dimensions(indexed, max_image_pixels)
            exr_report = {
                "dimensions": quick_dims,
                "channel_layouts": [],
                "value_ranges": {},
            }
        lane_reports.append(
            {
                "name": lane_name,
                "path": _relative_path(dataset_root, lane_directory),
                "dimension_group": lane_spec.get("dimension_group"),
                "frame_count": len(indexed),
                "first_frame": actual_frames[0] if actual_frames else None,
                "last_frame": actual_frames[-1] if actual_frames else None,
                "cadence": matched_cadence,
                **exr_report,
            }
        )

    dimension_groups: dict[str, dict[str, dict[str, int]]] = {}
    for lane_report in lane_reports:
        group = lane_report["dimension_group"]
        dimensions = lane_report["dimensions"]
        if group and dimensions is not None:
            dimension_groups.setdefault(group, {})[lane_report["name"]] = dimensions
    if report.check_mode in ("all", "spec-check"):
        for group, lane_dimensions in dimension_groups.items():
            unique_dimensions = {
                (dimensions["width"], dimensions["height"]) for dimensions in lane_dimensions.values()
            }
            if len(unique_dimensions) > 1:
                _finding(
                    report,
                    "error",
                    "dimensions.group_mismatch",
                    f"Dataset lanes in the {group} dimension group do not match.",
                    f"Export every {group} lane at the same resolution.",
                    sequence=sequence,
                    observed=lane_dimensions,
                    expected=f"all {group} lanes use one width and height",
                )

    render_dimensions_by_lane = dimension_groups.get("render", {})
    unique_render_dimensions = {
        (dimensions["width"], dimensions["height"])
        for dimensions in render_dimensions_by_lane.values()
    }
    target_dimensions_by_lane = dimension_groups.get("target", {})
    unique_target_dimensions = {
        (dimensions["width"], dimensions["height"])
        for dimensions in target_dimensions_by_lane.values()
    }
    if report.check_mode in ("all", "spec-check") and validated_target_resolution is not None:
        target_width, target_height = validated_target_resolution
        expected_target_dimensions = {
            "width": target_width,
            "height": target_height,
        }
        if len(unique_target_dimensions) == 1:
            target_lane_width, target_lane_height = next(iter(unique_target_dimensions))
            observed_target_dimensions = {
                "width": target_lane_width,
                "height": target_lane_height,
            }
            if observed_target_dimensions != expected_target_dimensions:
                _finding(
                    report,
                    "error",
                    "dimensions.target_mismatch",
                    "Target-resolution lane dimensions do not match TargetResolution.",
                    "Export target-resolution images using the dimensions declared by the metadata.",
                    sequence=sequence,
                    observed=observed_target_dimensions,
                    expected=expected_target_dimensions,
                )

        if len(unique_render_dimensions) == 1:
            factor = _scale_factor(report.scale)
            expected_render_dimensions = {
                "width": round(target_width / factor),
                "height": round(target_height / factor),
            }
            render_width, render_height = next(iter(unique_render_dimensions))
            observed_render_dimensions = {
                "width": render_width,
                "height": render_height,
            }
            if observed_render_dimensions != expected_render_dimensions:
                actual_ratio = {
                    "x": round(target_width / float(render_width), 4),
                    "y": round(target_height / float(render_height), 4),
                }
                _finding(
                    report,
                    "warning",
                    "dimensions.scale_mismatch",
                    "Render dimensions do not match TargetResolution and the nominal scale; replay will use actual render dimensions.",
                    "Verify whether the non-nominal scale ratio is intentional, or export render buffers at the expected scale dimensions.",
                    sequence=sequence,
                    observed={
                        **observed_render_dimensions,
                        "actual_ratio": actual_ratio,
                    },
                    expected={
                        **expected_render_dimensions,
                        "target": {
                            "width": target_width,
                            "height": target_height,
                        },
                        "scale": report.scale,
                    },
                )

    dimension_lane = profile.get("jitter", {}).get("dimension_lane")
    render_dimensions = next(
        (
            lane_report["dimensions"]
            for lane_report in lane_reports
            if lane_report["name"] == dimension_lane
        ),
        None,
    )
    motion_precision_report: dict[str, Any] | None = None
    if prediction_dir is not None:
        jitter_report = None
        jitter_verification = None
        depth_verification = None
        exposure_report = None
        parameter_resolution = None
        viewproj_verification = None
        optical_flow_verification = None
    else:
        mode = report.check_mode
        is_nfru = report.profile.startswith("nfru-")
        do_spec = mode in ("all", "spec-check")
        do_of = mode in ("all", "optical-flow")
        do_motion = mode in ("all", "motion")
        do_jitter = mode in ("all", "jitter")
        do_depth = mode in ("all", "depth")
        do_exposure = mode in ("all", "spec-check", "exposure")

        optical_flow_verification = (
            _verify_optical_flow(
                report, metadata, sequence, lane_indexed_files, lanes_to_check,
                validated_target_resolution, max_image_pixels,
            )
            if do_of
            else None
        )
        if mode == "optical-flow" and optical_flow_verification is None and not report.findings:
            report.not_applicable_reason = (
                "Dataset contains no optical_flow_p2 directory; optical flow is optional for NFRU replay."
            )

        cancellation_declared = metadata.get("MotionVectorsJitterCancellation", False)
        if (do_spec or do_motion) and not isinstance(cancellation_declared, bool):
            _finding(
                report, "error", "metadata.motion_vectors_jitter_cancellation.invalid",
                "MotionVectorsJitterCancellation must be boolean when present.",
                "Export true for jitter-containing motion, or false for already unjittered motion.",
                sequence=sequence, path=relative_metadata_path,
                observed=cancellation_declared, expected="boolean (legacy default: false)",
            )
        if mode == "spec-check":
            declared_rev_z = metadata.get("ReverseZ")
            if not isinstance(declared_rev_z, bool):
                missing_rz = "ReverseZ" not in metadata
                _finding(
                    report, "warning" if missing_rz else "error",
                    "depth.reverse_z.missing" if missing_rz else "depth.reverse_z.invalid",
                    "ReverseZ must explicitly declare the capture depth convention as a boolean.",
                    "Export ReverseZ=false for standard Z or ReverseZ=true for reversed Z.",
                    sequence=sequence, path=relative_metadata_path,
                    observed=declared_rev_z, expected="boolean ReverseZ declaration",
                )

        jitter_spec = profile.get("jitter", {})
        cadence_name = jitter_spec.get("cadence", "all")
        cadence_step = 2 if cadence_name == "even" else 1
        frames_by_index = _frame_metadata_by_index(metadata)
        cadence_frames = _frames_for_cadence(frame_numbers, cadence_name)

        need_motion_context = do_motion or do_jitter or do_depth
        motion_pairs: list[MotionPair] = []
        motion_resolution: dict[str, Any] | None = None
        if need_motion_context:
            motion_pairs = _collect_motion_pairs(
                report, metadata, sequence, lane_indexed_files,
                jitter_spec, render_dimensions, max_image_pixels,
            )
            motion_resolution = resolve_motion(
                motion_pairs,
                reference_is_ground_truth=is_nfru,
                declared_cancellation=cancellation_declared is True,
            )
            if do_motion:
                # Detect dynamic scenes whose motion vectors are identically zero across all sampled pairs
                if motion_pairs:
                    zero_mv_pairs = 0
                    dynamic_zero_mv_frames: list[int] = []
                    for mp in motion_pairs:
                        mv_max = float(np.max(np.abs(mp.motion))) if mp.motion.size else 0.0
                        if mv_max <= 1e-6:
                            zero_mv_pairs += 1
                            # Measure blurred frame-to-frame luma change to ignore sub-pixel jitter
                            diff = np.abs(mp.current - mp.previous)
                            if diff.shape[0] >= 4 and diff.shape[1] >= 4:
                                h4 = (diff.shape[0] // 4) * 4
                                w4 = (diff.shape[1] // 4) * 4
                                coarse_prev = mp.previous[:h4, :w4].reshape(h4 // 4, 4, w4 // 4, 4).mean(axis=(1, 3))
                                coarse_curr = mp.current[:h4, :w4].reshape(h4 // 4, 4, w4 // 4, 4).mean(axis=(1, 3))
                                coarse_diff = np.abs(coarse_curr - coarse_prev)
                            else:
                                coarse_diff = diff
                            med_d = float(np.median(coarse_diff))
                            p99_d = float(np.percentile(coarse_diff, 99.0))
                            # Exclude hard scene cuts (med_d > 0.12) while catching genuine scene motion
                            if med_d <= 0.12 and p99_d > 0.08:
                                dynamic_zero_mv_frames.append(mp.current_frame)
                    motion_resolution["zero_mv_pair_count"] = zero_mv_pairs
                    motion_resolution["dynamic_zero_mv_frames"] = dynamic_zero_mv_frames
                    if zero_mv_pairs == len(motion_pairs) and len(dynamic_zero_mv_frames) >= min(2, len(motion_pairs)):
                        _finding(
                            report,
                            "error",
                            "motion.all_zero_on_dynamic_scene",
                            "All sampled motion-vector frames are identically zero despite significant visual scene motion.",
                            "Verify the engine velocity pass is enabled, bound, and writing non-zero motion vectors for camera and moving objects.",
                            sequence=sequence,
                            path=relative_metadata_path,
                            observed={
                                "zero_mv_pairs": zero_mv_pairs,
                                "sampled_pairs": len(motion_pairs),
                                "dynamic_zero_mv_frames": dynamic_zero_mv_frames,
                            },
                            expected="non-zero motion vectors on frames with visible scene motion",
                        )

                confirmed_mv_mismatch = [
                    axis_name
                    for axis_idx, axis_name in enumerate("xy")
                    if motion_resolution["confirmed_axes"].get(axis_name)
                    and abs(float(motion_resolution["value"][axis_idx]) - 1.0) > 1e-6
                ]
                if confirmed_mv_mismatch:
                    _finding(
                        report, "error", "motion.scale.mismatch",
                        "Confirmed motion-vector scale/sign does not match the sequence metadata or default scale.",
                        "Update sequence MotionVectorScale metadata or use the recommended MotionVectorScale multiplier override in replay config.json.",
                        sequence=sequence, path=relative_metadata_path,
                        observed={
                            "confirmed_multiplier": motion_resolution["value"],
                            "mismatched_axes": confirmed_mv_mismatch,
                            "recommended_motion_vector_scale": motion_resolution.get("recommended_motion_vector_scale"),
                        },
                        expected={"MotionVectorScale_multiplier": [1.0, 1.0]},
                    )
                if motion_resolution["constant_bias_suspect"]:
                    _finding(
                        report, "warning", "motion.constant_bias.suspect",
                        "Persistent spatial median motion makes static-edge alignment worse than zero motion.",
                        "Inspect camera motion and constant vector offsets; do not subtract a median from genuine camera pans.",
                        sequence=sequence, path=relative_metadata_path,
                        observed=[row["spatial_median_motion_pixels"] for row in motion_resolution["evidence"]],
                        expected="backward motion improves temporal alignment over zero motion",
                    )
                prec_samples = _collect_motion_precision_samples(
                    metadata,
                    lane_indexed_files,
                    motion_pairs,
                    motion_resolution["value"],
                    max_image_pixels,
                )
                motion_precision_report = analyze_motion_precision(prec_samples)
                motion_Lane_path = next(
                    (lr["path"] for lr in lane_reports if lr["name"] == "motion"),
                    relative_metadata_path,
                )
                if motion_precision_report["status"] == "severe_quantization":
                    _finding(
                        report,
                        "error",
                        "motion.precision.severe_quantization",
                        "Motion vectors exhibit severe staircase quantization steps (>= 0.50 render px), causing visible banding or block artifacts.",
                        "Render and export velocity in floating-point precision (R16G16_SFLOAT or R32G32_SFLOAT) rather than 8-bit UNORM/SNORM.",
                        sequence=sequence,
                        path=motion_Lane_path,
                        observed={
                            "quantum_render_pixels": motion_precision_report["quantum_render_pixels"],
                            "plateau_ratio": motion_precision_report["plateau_ratio"],
                            "estimated_effective_bits": motion_precision_report["estimated_effective_bits"],
                        },
                        expected="continuous sub-pixel floating-point steps (< 0.15 render px)",
                    )
                elif motion_precision_report["status"] == "coarse_quantization":
                    _finding(
                        report,
                        "warning",
                        "motion.precision.coarse_quantization",
                        "Motion vectors exhibit coarse discrete quantization steps (0.15..0.50 render px), risking banding in smooth motion.",
                        "Verify the engine velocity render target precision; prefer R16G16_SFLOAT or R32G32_SFLOAT.",
                        sequence=sequence,
                        path=motion_Lane_path,
                        observed={
                            "quantum_render_pixels": motion_precision_report["quantum_render_pixels"],
                            "plateau_ratio": motion_precision_report["plateau_ratio"],
                            "estimated_effective_bits": motion_precision_report["estimated_effective_bits"],
                        },
                        expected="continuous sub-pixel floating-point steps (< 0.15 render px)",
                    )

        jitter_report = None
        jitter_verification = None
        jitter_resolution: dict[str, Any] | None = None
        cancellation_resolution: dict[str, Any] | None = None
        if do_jitter or mode == "spec-check":
            jitter_report = _validate_jitter(
                report,
                metadata,
                sequence,
                metadata_path,
                frame_numbers,
                render_dimensions,
                jitter_spec,
                include_distribution_quality=do_jitter,
            )
            if do_jitter and isinstance(jitter_report, dict) and artifacts_dir is not None:
                svg_rel = _render_jitter_scatter_svg(
                    jitter_report,
                    sequence,
                    artifacts_dir / "jitter" / f"scatter_{sequence}.svg",
                    artifact_base_dir,
                )
                if svg_rel is not None:
                    jitter_report["scatter_svg_path"] = svg_rel

        if need_motion_context and motion_resolution is not None:
            auth_target_report = report if do_jitter else ValidationReport(
                dataset=report.dataset,
                profile=report.profile,
                use_case=report.use_case,
                scale=report.scale,
                warning_policy=report.warning_policy,
                jitter_mode=report.jitter_mode,
            )
            computed_auth = _verify_jitter_authenticity(
                auth_target_report,
                dataset_root,
                sequence,
                metadata,
                metadata_path,
                frame_numbers,
                jitter_spec,
                lane_indexed_files,
                render_dimensions,
                max_image_pixels,
                motion_pairs,
                motion_resolution,
            )
            jitter_resolution, cancellation_resolution = resolve_jitter(
                motion_pairs,
                motion_resolution,
                computed_auth,
                cancellation_declared is True,
                reference_is_unjittered=is_nfru,
            )
            if do_jitter or (do_motion and is_nfru):
                if do_jitter:
                    jitter_verification = computed_auth
                confirmed_jitter_mismatch = [
                    axis_name
                    for axis_idx, axis_name in enumerate("xy")
                    if jitter_resolution["confirmed_axes"].get(axis_name)
                    and abs(float(jitter_resolution["value"][axis_idx]) - 1.0) > 1e-6
                ]
                if confirmed_jitter_mismatch:
                    _finding(
                        report, "error", "jitter.scale.mismatch",
                        "Confirmed pixel-domain jitter scale/sign does not match the sequence metadata jitter offsets.",
                        "Correct the exported jitter sign/scale in sequence metadata or use the recommended JitterScale override in replay config.json.",
                        sequence=sequence, path=relative_metadata_path,
                        observed={
                            "confirmed_multiplier": jitter_resolution["value"],
                            "mismatched_axes": confirmed_jitter_mismatch,
                        },
                        expected={"JitterScale_multiplier": [1.0, 1.0]},
                    )
                if do_jitter and not is_nfru and isinstance(jitter_verification, dict):
                    effective_cancellation = (
                        bool(cancellation_resolution["value"])
                        if cancellation_resolution["status"] == "confirmed"
                        else (cancellation_declared is True)
                    )
                    stability = evaluate_unjitter_stability(
                        motion_pairs,
                        motion_resolution,
                        jitter_verification,
                        jitter_resolution,
                        effective_cancellation,
                    )
                    jitter_verification["unjitter_stability"] = stability
                    if stability.get("status") == "residual_shake":
                        _finding(
                            report,
                            "error",
                            "jitter.unjitter_residual_shake",
                            "Static edges continue to oscillate after unjittering input color across all candidate JitterScale signs.",
                            "Check whether camera projection jitter lags frame metadata by 1 frame, uses the wrong FOV/aspect coordinate space, or is applied after tonemapping/UI.",
                            sequence=sequence,
                            path=relative_metadata_path,
                            observed={
                                "raw_median_step_pixels": stability.get("raw_median_step_pixels"),
                                "documented_median_step_pixels": stability.get("documented_median_step_pixels"),
                                "best_scale": stability.get("best_scale"),
                                "best_median_step_pixels": stability.get("best_median_step_pixels"),
                                "convergence_ratio": stability.get("convergence_ratio"),
                            },
                            expected="static-edge step residual <= 0.08 render px after unjittering",
                        )

            if (
                do_motion
                and isinstance(cancellation_declared, bool)
                and cancellation_resolution["status"] == "confirmed"
                and cancellation_resolution["value"] != cancellation_declared
                and "evidence" in cancellation_resolution
            ):
                _finding(
                    report, "error", "motion.jitter_cancellation.mismatch",
                    "Pixel-domain evidence supports a different motion-vector jitter cancellation setting.",
                    "Use the recommended MotionVectorsJitterCancellation override and inspect the effective context flag in replay.log.",
                    sequence=sequence, path=relative_metadata_path,
                    observed={"declared": cancellation_declared, "recommended": cancellation_resolution["value"]},
                    expected="motion jitter is cancelled exactly once",
                )

        depth_verification = None
        viewproj_verification = None
        reference: dict[str, Any] | None = None
        if do_depth and motion_resolution is not None and jitter_resolution is not None and cancellation_resolution is not None:
            reference = projection_reference(
                metadata,
                [frames_by_index[index] for index in cadence_frames if index in frames_by_index],
            )
            depth_verification = _verify_depth_convention(
                report, metadata, metadata_path, sequence, lane_indexed_files,
                jitter_spec, max_image_pixels, motion_resolution,
                motion_supported=motion_compensation_supported(motion_pairs, motion_resolution),
                jitter_scale=tuple(jitter_resolution["value"]),
                cancellation_override=(
                    cancellation_resolution["value"] if cancellation_resolution["status"] == "confirmed" else None
                ),
            )
            if artifacts_dir is not None and lane_indexed_files.get("depth"):
                previews = render_depth_previews(
                    sequence=sequence,
                    declared_reverse_z=depth_verification.get("declared_reverse_z"),
                    depth_files=lane_indexed_files["depth"],
                    read_depth_fn=lambda p: _read_exr_2d_signal(p, max_image_pixels, color=False),
                    output_dir=artifacts_dir / "depth" / sequence,
                    artifact_base_dir=artifact_base_dir,
                )
                if previews:
                    depth_verification["preview_artifacts"] = previews

            jitter_samples = {
                index: (x, y) for index, x, y in _extract_metadata_jitter_samples(
                    metadata, report.scale, cadence_frames, render_dimensions, jitter_spec,
                )
            }
            viewproj_verification = viewproj_jitter_evidence(
                metadata, frames_by_index, jitter_samples,
                (render_dimensions["width"], render_dimensions["height"]) if render_dimensions else (1, 1),
                reference,
                cadence_step=cadence_step,
            )
            if viewproj_verification["status"] == "jittered":
                _finding(
                    report, "error", "metadata.viewproj.jittered",
                    "ViewProjection contains high-frequency projection offsets matching the camera jitter.",
                    "Export unjittered ViewProjection matrices; FlipDepth and transpose cannot remove baked-in jitter.",
                    sequence=sequence, path=relative_metadata_path,
                    observed=viewproj_verification, expected="unjittered ViewProjection",
                )

        nfru_tonemap_resolution: dict[str, Any] | None = None
        if is_nfru and mode in ("all", "spec-check", "motion"):
            color_map = lane_indexed_files.get("color") or {}
            ordered_color_paths = [color_map[idx] for idx in sorted(color_map)]
            nfru_tonemap_resolution = _classify_nfru_input_color_space(
                ordered_color_paths,
                _read_dataset_config_tonemap(dataset_root),
                max_image_pixels,
            )

        parameter_resolution = None
        if mode == "all" and motion_resolution is not None and jitter_resolution is not None and cancellation_resolution is not None and depth_verification is not None and reference is not None:
            reverse_z_param, flip_param = _resolve_depth_parameters(depth_verification)
            transpose = reference["transpose_view_projection"] if is_nfru else None
            transpose_candidates = [transpose]
            if is_nfru and transpose is None:
                transpose, transpose_candidates = True, [True, False]
            effective_jitter_res = jitter_resolution
            if is_nfru and True not in (cancellation_resolution.get("candidates") or []):
                effective_jitter_res = {
                    "status": "confirmed",
                    "value": [1.0, 1.0],
                    "candidates": [[1.0, 1.0]],
                    "confirmed_axes": {"x": True, "y": True},
                    "reason": "NFRU presentColor is unjittered and MotionVectorsJitterCancellation is disabled.",
                }
            parameter_resolution = {
                "motion_vector_scale": motion_resolution,
                "jitter_scale": effective_jitter_res,
                "reverse_z": reverse_z_param,
                "flip_depth": flip_param,
                "motion_vectors_jitter_cancellation": cancellation_resolution,
                "transpose_view_projection": {
                    "status": reference["status"] if is_nfru else "inconclusive",
                    "value": transpose,
                    "candidates": transpose_candidates,
                    "reason": (
                        "Matrix layout matching the near plane." if is_nfru and reference["status"] == "confirmed"
                        else "Compare the NFRU loader default and alternate layout." if is_nfru
                        else "NSS does not consume ViewProjection."
                    ),
                },
            }
            if is_nfru and nfru_tonemap_resolution is not None:
                parameter_resolution["tonemap"] = nfru_tonemap_resolution
            report.replay_recommendations[sequence] = build_replay_recommendation(parameter_resolution)
        elif mode in ("spec-check", "motion", "jitter", "depth"):
            partial_params: dict[str, Any] = {}
            if is_nfru and nfru_tonemap_resolution is not None:
                partial_params["tonemap"] = nfru_tonemap_resolution
            if do_motion and motion_resolution is not None and cancellation_resolution is not None:
                partial_params["motion_vector_scale"] = motion_resolution
                partial_params["motion_vectors_jitter_cancellation"] = cancellation_resolution
                if is_nfru and jitter_resolution is not None:
                    if True not in (cancellation_resolution.get("candidates") or []):
                        partial_params["jitter_scale"] = {
                            "status": "confirmed",
                            "value": [1.0, 1.0],
                            "candidates": [[1.0, 1.0]],
                            "confirmed_axes": {"x": True, "y": True},
                            "reason": "NFRU presentColor is unjittered and MotionVectorsJitterCancellation is disabled.",
                        }
                    else:
                        partial_params["jitter_scale"] = jitter_resolution
            if do_jitter and jitter_resolution is not None:
                partial_params["jitter_scale"] = jitter_resolution
            if do_depth and depth_verification is not None and reference is not None:
                reverse_z_param, flip_param = _resolve_depth_parameters(depth_verification)
                transpose = reference["transpose_view_projection"] if is_nfru else None
                transpose_candidates = [transpose]
                if is_nfru and transpose is None:
                    transpose, transpose_candidates = True, [True, False]
                partial_params["reverse_z"] = reverse_z_param
                partial_params["flip_depth"] = flip_param
                partial_params["transpose_view_projection"] = {
                    "status": reference["status"] if is_nfru else "inconclusive",
                    "value": transpose,
                    "candidates": transpose_candidates,
                    "reason": (
                        "Matrix layout matching the near plane." if is_nfru and reference["status"] == "confirmed"
                        else "Compare the NFRU loader default and alternate layout." if is_nfru
                        else "NSS does not consume ViewProjection."
                    ),
                }
            if partial_params:
                parameter_resolution = partial_params

        exposure_report = (
            _validate_exposure(
                report,
                metadata,
                sequence,
                metadata_path,
                frame_numbers,
                profile.get("exposure", {}),
                exposure_override,
            )
            if do_exposure
            else None
        )

    sequence_entry: dict[str, Any] = {
        "sequence": sequence,
        "metadata": relative_metadata_path,
        "frame_count": len(frame_numbers),
        "lanes": lane_reports,
        "jitter": jitter_report,
        "exposure": exposure_report,
    }
    if motion_precision_report is not None:
        sequence_entry["motion_precision"] = motion_precision_report
    if jitter_verification is not None:
        sequence_entry["jitter_verification"] = jitter_verification
    if depth_verification is not None:
        sequence_entry["depth_verification"] = depth_verification
    if optical_flow_verification is not None:
        sequence_entry["optical_flow_verification"] = optical_flow_verification
    if parameter_resolution is not None:
        sequence_entry["parameter_resolution"] = parameter_resolution
    if prediction_dir is None and is_nfru and nfru_tonemap_resolution is not None:
        sequence_entry["input_color_space"] = nfru_tonemap_resolution.get("input_color_space")
    if viewproj_verification is not None:
        sequence_entry["viewproj_jitter_verification"] = viewproj_verification
    report.sequences.append(sequence_entry)


def _validate_orphan_sequences(
    report: ValidationReport,
    profile: dict[str, Any],
    metadata_sequences: set[str],
) -> None:
    dataset_root = Path(report.dataset)
    lane_directories = [
        (lane_name, directory)
        for lane_name, lane_spec in profile["lanes"].items()
        for template in lane_spec["paths"]
        for directory in sorted(dataset_root.glob(template.format(sequence="*", scale=report.scale)))
        if directory.is_dir()
    ]
    lane_containers = {
        parent for _, directory in lane_directories if directory.name.isdigit()
        for parent in directory.parents
    }
    reported: set[tuple[str, str]] = set()
    for lane_name, lane_directory in lane_directories:
        if lane_directory.name in metadata_sequences:
            continue
        if lane_directory in lane_containers and not any(
            path.suffix.lower() == ".exr" for path in lane_directory.iterdir()
        ):
            continue
        relative_lane_path = _relative_path(dataset_root, lane_directory)
        finding_key = (lane_name, relative_lane_path)
        if finding_key in reported:
            continue
        reported.add(finding_key)
        if not lane_directory.name.isdigit():
            _finding(
                report,
                "info",
                "lane.directory.excluded",
                f"Direct entries in this {lane_name} directory have no numeric sequence identifier and were not scanned.",
                "Validate experimental results separately using a layout with matching sequence metadata.",
                path=relative_lane_path,
                observed=lane_directory.name,
                expected="numeric sequence directory matching root metadata",
            )
            continue
        report.complete_scan = False
        _finding(
            report,
            "error",
            f"lane.{lane_name}.orphan_sequence",
            f"{lane_name} lane contains a sequence with no matching root metadata.",
            "Add the matching numeric sequence JSON or remove the orphaned lane directory.",
            sequence=lane_directory.name,
            path=relative_lane_path,
            observed=lane_directory.name,
            expected="matching <sequence>.json at the dataset root",
        )


def validate_dataset(
    dataset_path: str | Path,
    profile_name: str = "auto",
    *,
    use_case: str = "replay",
    scale: str | None = None,
    warning_policy: str = "allow",
    max_image_pixels: int | None = None,
    exposure_override: float | None = None,
    jitter_mode: str = "auto",
    prediction_dir: str | Path | None = None,
    expected_frames: int | str | Sequence[int] | None = None,
    sequence_filter: str | None = None,
    check_mode: str = "all",
    skill: str | None = None,
    artifacts_dir: str | Path | None = None,
    artifact_base_dir: str | Path | None = None,
) -> ValidationReport:
    if check_mode not in CHECK_MODES:
        raise ValidationError(f"Unknown check_mode {check_mode!r}; choose from {CHECK_MODES}")
    if use_case not in USE_CASES:
        raise ValidationError(f"Unknown use case {use_case!r}; choose from {sorted(USE_CASES)}")
    if warning_policy not in WARNING_POLICIES:
        raise ValidationError(
            f"Unknown warning policy {warning_policy!r}; choose from {sorted(WARNING_POLICIES)}"
        )
    if jitter_mode not in JITTER_MODES:
        raise ValidationError(
            f"Unknown jitter mode {jitter_mode!r}; choose from {sorted(JITTER_MODES)}"
        )
    if max_image_pixels is not None and max_image_pixels <= 0:
        raise ValidationError("max_image_pixels must be positive when provided")
    if exposure_override is not None:
        if (
            not isinstance(exposure_override, (int, float))
            or isinstance(exposure_override, bool)
            or not math.isfinite(float(exposure_override))
            or float(exposure_override) <= 0.0
        ):
            raise ValidationError("exposure_override must be a finite value greater than zero")
        exposure_override = float(exposure_override)
    if scale is not None:
        if not scale.startswith("x") or len(scale) == 1:
            raise ValidationError(f"Scale must use dataset directory form such as 'x2', got {scale!r}")
        _scale_factor(scale)

    resolved_prediction_dir: Path | None = None
    if prediction_dir is not None:
        resolved_prediction_dir = Path(prediction_dir).expanduser().resolve()

    dataset_root = Path(dataset_path).expanduser().resolve()
    if not dataset_root.is_dir():
        raise ValidationError(f"Dataset path is not a directory: {dataset_root}")

    resolved_scale = resolve_dataset_scale(
        dataset_root, scale=scale, sequence=sequence_filter
    )
    if profile_name == "auto":
        profile_name = infer_dataset_profile(
            dataset_root, scale=resolved_scale, sequence=sequence_filter or "0000"
        )

    try:
        profile = load_profile(profile_name)
    except ProfileError as error:
        raise ValidationError(str(error)) from error
    if use_case not in profile["supported_use_cases"]:
        raise ValidationError(f"Profile {profile_name!r} does not support use case {use_case!r}")

    resolved_artifacts_dir = Path(artifacts_dir).expanduser().resolve() if artifacts_dir is not None else None
    resolved_artifact_base = Path(artifact_base_dir).expanduser().resolve() if artifact_base_dir is not None else None
    if resolved_artifacts_dir is not None and (
        resolved_artifacts_dir == dataset_root or dataset_root in resolved_artifacts_dir.parents
    ):
        raise ValidationError("artifacts_dir must be outside the dataset root to preserve read-only validation.")

    report = ValidationReport(
        dataset=str(dataset_root),
        profile=profile_name,
        use_case=use_case,
        scale=resolved_scale,
        warning_policy=warning_policy,
        jitter_mode=jitter_mode,
        check_mode=check_mode,
        skill=skill,
        prediction_dir=str(resolved_prediction_dir) if resolved_prediction_dir is not None else None,
    )

    if check_mode == "jitter" and profile_name.startswith("nfru-"):
        report.not_applicable_reason = (
            "NFRU operates on unjittered presentColor and does not perform spatial unjittering; "
            "use motion-analysis for MV jitter cancellation and depth-analysis for ViewProjection jitter checks."
        )
        return report
    if check_mode == "exposure" and profile_name.startswith("nfru-"):
        report.not_applicable_reason = (
            "NFRU has no SDK exposure input or internal HDR tonemapping pass; "
            "metadata Exposure positivity for replay loading is checked by spec-check."
        )
        return report
    if check_mode == "optical-flow" and not profile_name.startswith("nfru-"):
        report.not_applicable_reason = (
            "NSS does not consume optical-flow inputs; optical-flow-analysis applies only to NFRU captures."
        )
        return report
    metadata_paths: list[Path] = []
    for metadata_path in sorted(
        path for path in dataset_root.glob("*.json") if path.stem.isdigit()
    ):
        try:
            resolved_metadata_path = metadata_path.resolve(strict=True)
        except OSError as error:
            report.complete_scan = False
            _finding(
                report,
                "error",
                "file.path.unreadable",
                "A sequence metadata path cannot be resolved.",
                "Repair or remove the broken metadata file entry.",
                sequence=metadata_path.stem,
                path=_relative_path(dataset_root, metadata_path),
                observed=str(error),
                expected="readable JSON file under the dataset root",
            )
            continue
        if dataset_root not in resolved_metadata_path.parents:
            report.complete_scan = False
            _finding(
                report,
                "error",
                "file.path.outside_dataset",
                "A sequence metadata file resolves outside the selected dataset root.",
                "Replace external links with metadata stored inside the dataset.",
                sequence=metadata_path.stem,
                path=_relative_path(dataset_root, metadata_path),
                observed=str(resolved_metadata_path),
                expected=str(dataset_root),
            )
            continue
        if resolved_metadata_path.is_file():
            metadata_paths.append(metadata_path)

    if scale is None and metadata_paths:
        candidates = [p for p in metadata_paths if sequence_filter is None or p.stem == sequence_filter]
        report.scale = _default_scale(candidates or metadata_paths)

    if resolved_prediction_dir is None and check_mode in ("all", "spec-check"):
        _validate_orphan_sequences(
            report,
            profile,
            {path.stem for path in metadata_paths},
        )
    if not metadata_paths:
        report.complete_scan = False
        _finding(
            report,
            "error",
            "dataset.sequence_metadata.missing",
            "No numeric sequence metadata files were found at the dataset root.",
            "Add sequence metadata such as 0000.json at the dataset root.",
            path=".",
            observed=0,
            expected="one or more numeric .json files",
        )
        return report

    effective_sequence_filter = sequence_filter
    if (
        effective_sequence_filter is None
        and resolved_prediction_dir is not None
        and resolved_prediction_dir.name.isdigit()
        and any(p.stem == resolved_prediction_dir.name for p in metadata_paths)
    ):
        effective_sequence_filter = resolved_prediction_dir.name

    if effective_sequence_filter is not None:
        metadata_paths = [p for p in metadata_paths if p.stem == effective_sequence_filter]
        if not metadata_paths:
            raise ValidationError(
                f"Requested sequence {effective_sequence_filter!r} was not found under {dataset_root}"
            )

    for metadata_path in metadata_paths:
        _validate_sequence(
            report,
            profile,
            metadata_path,
            max_image_pixels,
            exposure_override,
            prediction_dir=resolved_prediction_dir,
            expected_frames_spec=expected_frames,
            artifacts_dir=resolved_artifacts_dir,
            artifact_base_dir=resolved_artifact_base,
        )
    return report


def validate_replay_manifest(
    manifest_path: str | Path,
    *,
    dataset_path_override: str | Path | None = None,
    profile_override: str | None = None,
    expected_frames_override: int | str | Sequence[int] | None = None,
    warning_policy: str = "allow",
    max_image_pixels: int | None = None,
) -> dict[str, Any]:
    resolved_manifest = Path(manifest_path).expanduser().resolve()
    if not resolved_manifest.is_file():
        raise ValidationError(f"Replay manifest does not exist: {resolved_manifest}")
    try:
        manifest = json.loads(resolved_manifest.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise ValidationError(f"Cannot read replay manifest {resolved_manifest}: {error}") from error
    if not isinstance(manifest, dict):
        raise ValidationError(f"Replay manifest must be a JSON object: {resolved_manifest}")

    dataset_value = dataset_path_override if dataset_path_override is not None else manifest.get("dataset")
    if not isinstance(dataset_value, (str, Path)) or not str(dataset_value):
        raise ValidationError("Replay manifest dataset must be a non-empty path string")
    dataset_root = Path(dataset_value).expanduser().resolve()

    sample = str(manifest.get("sample", "nss")).lower()
    sequence = str(manifest.get("sequence", "0000"))
    scale = str(manifest.get("scale", "x2"))
    requested_frames = (
        expected_frames_override
        if expected_frames_override is not None
        else manifest.get("requested_frames")
    )

    if profile_override:
        profile_name = profile_override
    elif sample == "nss":
        profile_name = "nss-replay-v1"
    elif sample == "nfru":
        if (dataset_root / scale / "motion_m2" / sequence).is_dir():
            profile_name = "nfru-replay-v1"
        elif (dataset_root / scale / "motion_t-2" / sequence).is_dir():
            profile_name = "nfru-replay-legacy"
        else:
            profile_name = "nfru-replay-v1"
    else:
        raise ValidationError(f"Unsupported sample in replay manifest: {sample!r}")

    variants = manifest.get("variants")
    if not isinstance(variants, list) or not variants:
        raise ValidationError("Replay manifest contains no variants")
    if any(not isinstance(variant, dict) for variant in variants):
        raise ValidationError("Replay manifest variants must be JSON objects")
    variant_ids: set[str] = set()
    for variant in variants:
        variant_id = variant.get("variant_id")
        if not isinstance(variant_id, str) or re.fullmatch(r"[A-Za-z0-9._-]+", variant_id) is None:
            raise ValidationError("Replay variant_id must be a non-empty filename-safe identifier")
        if variant_id in variant_ids:
            raise ValidationError(f"Duplicate replay variant_id: {variant_id}")
        variant_ids.add(variant_id)

    manifest_dir = resolved_manifest.parent
    variant_reports: list[dict[str, Any]] = []
    valid_variants: list[str] = []
    failed_variants: list[str] = []
    total_files_scanned = 0

    for variant in variants:
        variant_id = variant["variant_id"]
        replay_status = str(variant.get("status", "FAIL"))
        raw_exr_dir = variant.get("output_exr_dir")
        if raw_exr_dir is not None and not isinstance(raw_exr_dir, str):
            raise ValidationError("Replay variant output_exr_dir must be a non-empty string")
        if not raw_exr_dir:
            failed_variants.append(variant_id)
            variant_reports.append(
                {
                    "variant_id": variant_id,
                    "replay_status": replay_status,
                    "status": "FAIL",
                    "output_exr_dir": None,
                    "frame_count": 0,
                    "dimensions": None,
                    "findings": [
                        {
                            "severity": "error",
                            "check_id": "lane.prediction.missing",
                            "message": "Variant has no output_exr_dir in replay manifest.",
                            "remediation": "Ensure replay saves EXR frames to output_exr_dir.",
                        }
                    ],
                }
            )
            continue

        exr_dir_path = Path(raw_exr_dir)
        if not exr_dir_path.is_absolute():
            exr_dir_path = (manifest_dir / exr_dir_path).resolve()

        v_report = validate_dataset(
            dataset_root,
            profile_name,
            use_case="replay",
            scale=scale,
            warning_policy=warning_policy,
            max_image_pixels=max_image_pixels,
            prediction_dir=exr_dir_path,
            expected_frames=requested_frames,
            sequence_filter=sequence,
        )
        v_dict = v_report.to_dict()
        total_files_scanned += v_report.files_scanned
        pred_lane = next(
            (
                lane
                for seq in v_dict.get("sequences", [])
                for lane in seq.get("lanes", [])
                if lane.get("name") == "prediction"
            ),
            None,
        )
        v_status = "PASS" if (replay_status == "PASS" and v_report.status == "PASS") else "FAIL"
        if v_status == "PASS":
            valid_variants.append(variant_id)
        else:
            failed_variants.append(variant_id)

        variant_reports.append(
            {
                "variant_id": variant_id,
                "replay_status": replay_status,
                "status": v_status,
                "output_exr_dir": str(exr_dir_path),
                "frame_count": pred_lane["frame_count"] if pred_lane else 0,
                "dimensions": pred_lane["dimensions"] if pred_lane else None,
                "channel_layouts": pred_lane["channel_layouts"] if pred_lane else [],
                "findings": v_dict["findings"],
            }
        )

    overall_status = "PASS" if (valid_variants and not failed_variants) else "FAIL"
    return {
        "schema_version": 1,
        "mode": "replay_manifest",
        "replay_manifest": str(resolved_manifest),
        "dataset": str(dataset_root),
        "profile": profile_name,
        "sample": sample,
        "sequence": sequence,
        "scale": scale,
        "requested_frames": requested_frames,
        "status": overall_status,
        "summary": {
            "total_variants": len(variant_reports),
            "valid_variants": len(valid_variants),
            "failed_variants": len(failed_variants),
            "files_scanned": total_files_scanned,
        },
        "valid_variant_ids": valid_variants,
        "failed_variant_ids": failed_variants,
        "variants": variant_reports,
    }
