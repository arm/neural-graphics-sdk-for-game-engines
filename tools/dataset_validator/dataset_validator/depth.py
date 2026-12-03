# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

import math
from typing import Any

import numpy as np


DEPTH_GRID_SIDE = 32
MIN_DEPTH_SAMPLES = 64
NEAR_PLANE_RELATIVE_TOLERANCE = 0.05
DEPTH_INLIER_PIXELS = 0.5
MIN_DEPTH_SEPARATION_PIXELS = 2.0
MIN_DEPTH_INLIER_FRACTION = 0.8
MAX_ALTERNATIVE_INLIER_FRACTION = 0.2
MIN_VIEWPROJ_JITTER_PAIRS = 4
MIN_VIEWPROJ_JITTER_CORRELATION = 0.98
MAX_VIEWPROJ_JITTER_ERROR_PIXELS = 0.05
VIEWPROJ_JITTER_SCALE_TOLERANCE = 0.2


def _perspective_projection(
    metadata: dict[str, Any], frame: dict[str, Any], *, column_major: bool | None = None,
) -> tuple[np.ndarray, np.ndarray, bool] | None:
    values = frame.get("ViewProjection")
    near = frame.get("CameraNearPlane", metadata.get("NearPlane"))
    if column_major is None:
        column_major = metadata.get("ViewProjectionColumnMajor", False)
    if (
        not isinstance(values, list)
        or len(values) != 16
        or not all(isinstance(v, (int, float)) and not isinstance(v, bool) for v in values)
        or not isinstance(near, (int, float))
        or isinstance(near, bool)
        or not math.isfinite(near)
        or near <= 0.0
        or not isinstance(column_major, bool)
    ):
        return None
    matrix = np.asarray(values, dtype=np.float64).reshape(
        (4, 4), order="F" if column_major else "C"
    )
    if not np.all(np.isfinite(matrix)):
        return None
    try:
        inverse = np.linalg.inv(matrix)
    except np.linalg.LinAlgError:
        return None
    # A perspective camera's eye maps to a clip-space point with w=0.
    eye_h = inverse @ np.array([0.0, 0.0, 1.0, 0.0])
    if not np.all(np.isfinite(eye_h)) or abs(eye_h[3]) < 1e-12:
        return None
    eye = eye_h[:3] / eye_h[3]
    distances = []
    for z in (0.0, 1.0):
        point_h = inverse @ np.array([0.0, 0.0, z, 1.0])
        distance = (
            float(np.linalg.norm(point_h[:3] / point_h[3] - eye))
            if abs(point_h[3]) >= 1e-12
            else math.inf
        )
        distances.append(distance)
    near_endpoint = int(distances[1] < distances[0])
    if not math.isclose(
        distances[near_endpoint], near, rel_tol=NEAR_PLANE_RELATIVE_TOLERANCE
    ) or distances[1 - near_endpoint] <= near * 2.0:
        return None
    return matrix, inverse, bool(near_endpoint)


def projection_reference(metadata: dict[str, Any], frames: list[dict[str, Any]]) -> dict[str, Any]:
    candidates = []
    for column_major in (False, True):
        projections = [
            projection for frame in frames
            if (projection := _perspective_projection(metadata, frame, column_major=column_major)) is not None
        ]
        conventions = {projection[2] for projection in projections}
        if projections and len(conventions) == 1:
            candidates.append({
                "column_major": column_major,
                "viewproj_reverse_z": projections[0][2],
                "transpose_view_projection": not column_major,
                "sampled_frames": len(projections),
            })
    declared_layout = metadata.get("ViewProjectionColumnMajor")
    if len(candidates) > 1 and isinstance(declared_layout, bool):
        candidates = [candidate for candidate in candidates if candidate["column_major"] == declared_layout]
    if len(candidates) == 1:
        return {"status": "confirmed", **candidates[0]}
    return {
        "status": "inconclusive", "viewproj_reverse_z": None,
        "transpose_view_projection": None, "sampled_frames": 0,
        "reason": "No unique, consistent perspective matrix layout matching the near plane.",
    }


def viewproj_jitter_evidence(
    metadata: dict[str, Any],
    frames: dict[int, dict[str, Any]],
    jitters: dict[int, tuple[float, float]],
    dimensions: tuple[int, int],
    reference: dict[str, Any],
    *,
    cadence_step: int = 1,
) -> dict[str, Any]:
    if reference["status"] != "confirmed":
        return {"status": "inconclusive", "reason": reference["reason"]}
    centers = {}
    for index in sorted(set(frames) & set(jitters)):
        projection = _perspective_projection(metadata, frames[index], column_major=reference["column_major"])
        if projection is None:
            continue
        matrix = projection[0]
        forward = matrix[3, :3]
        norm = float(np.dot(forward, forward))
        if norm <= 1e-12:
            continue
        # Dotting out the camera's forward basis removes view rotation/translation.
        centers[index] = np.array([
            np.dot(matrix[axis, :3], forward) / norm for axis in (0, 1)
        ]) * np.asarray(dimensions) * 0.5
    center_deltas, jitter_deltas = [], []
    indices = sorted(centers)
    for previous, current in zip(indices, indices[1:]):
        if current - previous != cadence_step or frames[current].get("Reset", False):
            continue
        center_deltas.append(centers[current] - centers[previous])
        jitter_deltas.append(np.asarray(jitters[current]) - jitters[previous])
    axes = []
    for axis in (0, 1):
        observed = np.asarray([delta[axis] for delta in center_deltas])
        expected = np.asarray([delta[axis] for delta in jitter_deltas])
        entry: dict[str, Any] = {"axis": "xy"[axis], "jittered": False}
        if (
            len(expected) >= MIN_VIEWPROJ_JITTER_PAIRS
            and float(np.std(expected)) > MAX_VIEWPROJ_JITTER_ERROR_PIXELS
            and float(np.std(observed)) > MAX_VIEWPROJ_JITTER_ERROR_PIXELS
        ):
            slope = float(np.dot(expected, observed) / np.dot(expected, expected))
            correlation = float(np.corrcoef(expected, observed)[0, 1])
            error = float(np.sqrt(np.mean(np.square(observed - slope * expected))))
            flips = float(np.mean(expected[1:] * expected[:-1] < 0))
            entry.update({
                "signed_correlation": correlation, "scale": slope,
                "residual_pixels": error, "sign_flip_rate": flips,
                "jittered": bool(
                    abs(correlation) >= MIN_VIEWPROJ_JITTER_CORRELATION
                    and abs(abs(slope) - 1.0) <= VIEWPROJ_JITTER_SCALE_TOLERANCE
                    and error <= MAX_VIEWPROJ_JITTER_ERROR_PIXELS and flips >= 0.5
                ),
            })
        axes.append(entry)
    jittered = any(axis["jittered"] for axis in axes)
    constant = bool(center_deltas) and np.max(np.abs(center_deltas)) < MAX_VIEWPROJ_JITTER_ERROR_PIXELS
    return {
        "status": "jittered" if jittered else "unjittered" if constant else "inconclusive",
        "sampled_frame_pairs": len(center_deltas), "axes": axes,
    }


def depth_motion_evidence(
    metadata: dict[str, Any],
    previous_frame: dict[str, Any],
    current_frame: dict[str, Any],
    depth: np.ndarray,
    motion: np.ndarray,
    previous_jitter: tuple[float, float],
    current_jitter: tuple[float, float],
    *,
    motion_scale_multiplier: tuple[float, float] = (1.0, 1.0),
) -> dict[str, Any]:
    result: dict[str, Any] = {
        "observed_reverse_z": None, "observed_depth_reverse_z": None, "flip_depth": None,
    }
    previous = _perspective_projection(metadata, previous_frame)
    current = _perspective_projection(metadata, current_frame)
    if previous is None or current is None or previous[2] != current[2]:
        return {**result, "reason": "No consistent perspective ViewProjection/near-plane reference"}
    result["viewproj_reverse_z"] = current[2]
    if depth.ndim != 2 or motion.shape != (*depth.shape, 2):
        return {**result, "reason": "Depth and backward motion must have matching render dimensions"}
    height, width = depth.shape
    mv_scale = current_frame.get("MotionVectorScale", [-width, -height])
    if (
        not isinstance(mv_scale, list)
        or len(mv_scale) != 2
        or not all(
            isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(v)
            for v in mv_scale
        )
    ):
        return {**result, "reason": "No finite motion-vector scale reference"}
    y, x = np.meshgrid(
        np.linspace(0, height - 1, min(height, DEPTH_GRID_SIDE), dtype=int),
        np.linspace(0, width - 1, min(width, DEPTH_GRID_SIDE), dtype=int),
        indexing="ij",
    )
    x, y = x.ravel(), y.ravel()
    z = depth[y, x].astype(np.float64)
    vectors = motion[y, x].astype(np.float64)
    valid = np.isfinite(z) & (z > 0.0) & (z < 1.0) & np.all(np.isfinite(vectors), axis=1)
    if np.count_nonzero(valid) < MIN_DEPTH_SAMPLES:
        return {**result, "reason": "Too few finite, non-background depth/motion samples"}
    uv = np.column_stack(((x[valid] + 0.5) / width, (y[valid] + 0.5) / height))
    z, vectors = z[valid], vectors[valid]
    dimensions = np.array([width, height], dtype=np.float64)
    current_uv = uv + np.asarray(current_jitter) / dimensions
    mv_dimensions = dimensions
    if metadata.get("DisplayResolutionMotionVectors", False):
        resolution = metadata.get("TargetResolution", {})
        target = [resolution.get("X"), resolution.get("Y")] if isinstance(resolution, dict) else []
        if len(target) != 2 or not all(
            isinstance(v, int) and not isinstance(v, bool) and v > 0 for v in target
        ):
            return {**result, "reason": "No valid display-resolution motion reference"}
        mv_dimensions = np.asarray(target, dtype=np.float64)
    observed_uv = current_uv + vectors * np.asarray(mv_scale) * motion_scale_multiplier / mv_dimensions
    if metadata.get("MotionVectorsJitterCancellation", False):
        observed_uv += (np.asarray(previous_jitter) - np.asarray(current_jitter)) / dimensions

    projected_uv = []
    projected_visible = []
    for flip_depth in (False, True):
        projection_z = 1.0 - z if flip_depth else z
        clip_uv = current_uv * np.array([1.0, -1.0]) + np.array([0.0, 1.0])
        clip = np.column_stack((clip_uv * 2.0 - 1.0, projection_z, np.ones_like(z)))
        previous_clip = (previous[0] @ current[1] @ clip.T).T
        projected_visible.append(previous_clip[:, 3] > 1e-6)
        finite = np.all(np.isfinite(previous_clip), axis=1) & (np.abs(previous_clip[:, 3]) > 1e-12)
        mapped = np.full((len(z), 2), np.nan)
        mapped[finite] = previous_clip[finite, :2] / previous_clip[finite, 3, None] * 0.5 + 0.5
        mapped[:, 1] = 1.0 - mapped[:, 1]
        projected_uv.append(mapped)

    usable = (
        np.all(np.isfinite(projected_uv[0]), axis=1)
        & np.all(np.isfinite(projected_uv[1]), axis=1)
        & np.all((observed_uv >= 0.0) & (observed_uv <= 1.0), axis=1)
    )
    if np.count_nonzero(usable) < MIN_DEPTH_SAMPLES:
        return {**result, "reason": "Too few valid backward correspondences"}
    separation = float(np.median(np.linalg.norm(
        (projected_uv[0][usable] - projected_uv[1][usable]) * dimensions, axis=1
    )))
    fractions = []
    for mapped, visible in zip(projected_uv, projected_visible):
        error = np.linalg.norm((mapped[usable] - observed_uv[usable]) * dimensions, axis=1)
        fractions.append(float(np.mean((error <= DEPTH_INLIER_PIXELS) & visible[usable])))
    result.update({
        "samples": int(np.count_nonzero(usable)),
        "candidate_separation_pixels": separation,
        "direct_inlier_fraction": fractions[0],
        "flipped_inlier_fraction": fractions[1],
        "standard_z_inlier_fraction": fractions[int(current[2])],
        "reversed_z_inlier_fraction": fractions[int(not current[2])],
    })
    if separation >= MIN_DEPTH_SEPARATION_PIXELS:
        for flip_depth in (False, True):
            if (
                fractions[int(flip_depth)] >= MIN_DEPTH_INLIER_FRACTION
                and fractions[int(not flip_depth)] <= MAX_ALTERNATIVE_INLIER_FRACTION
            ):
                observed = bool(current[2] ^ flip_depth)
                return {
                    **result, "observed_reverse_z": observed,
                    "observed_depth_reverse_z": observed,
                    "depth_matches_viewproj": not flip_depth, "flip_depth": flip_depth,
                }
    return {**result, "reason": "Insufficient parallax or ambiguous/dynamic motion evidence"}


DEPTH_PREVIEW_WIDTH = 640
DEPTH_PREVIEW_HEIGHT = 360
DEPTH_PREVIEW_MAX_FRAMES = 4

_GLYPHS_5X7: dict[str, tuple[str, ...]] = {
    "A": ("01110", "10001", "10001", "11111", "10001", "10001", "10001"),
    "B": ("11110", "10001", "10001", "11110", "10001", "10001", "11110"),
    "C": ("01110", "10001", "10000", "10000", "10000", "10001", "01110"),
    "D": ("11100", "10010", "10001", "10001", "10001", "10010", "11100"),
    "E": ("11111", "10000", "10000", "11110", "10000", "10000", "11111"),
    "F": ("11111", "10000", "10000", "11110", "10000", "10000", "10000"),
    "G": ("01110", "10001", "10000", "10111", "10001", "10001", "01110"),
    "H": ("10001", "10001", "10001", "11111", "10001", "10001", "10001"),
    "I": ("11111", "00100", "00100", "00100", "00100", "00100", "11111"),
    "J": ("00111", "00010", "00010", "00010", "10010", "10010", "01100"),
    "K": ("10001", "10010", "10100", "11000", "10100", "10010", "10001"),
    "L": ("10000", "10000", "10000", "10000", "10000", "10000", "11111"),
    "M": ("10001", "11011", "10101", "10101", "10001", "10001", "10001"),
    "N": ("10001", "11001", "10101", "10011", "10001", "10001", "10001"),
    "O": ("01110", "10001", "10001", "10001", "10001", "10001", "01110"),
    "P": ("11110", "10001", "10001", "11110", "10000", "10000", "10000"),
    "Q": ("01110", "10001", "10001", "10001", "10101", "10010", "01101"),
    "R": ("11110", "10001", "10001", "11110", "10100", "10010", "10001"),
    "S": ("01111", "10000", "10000", "01110", "00001", "00001", "11110"),
    "T": ("11111", "00100", "00100", "00100", "00100", "00100", "00100"),
    "U": ("10001", "10001", "10001", "10001", "10001", "10001", "01110"),
    "V": ("10001", "10001", "10001", "10001", "10001", "01010", "00100"),
    "W": ("10001", "10001", "10001", "10101", "10101", "11011", "10001"),
    "X": ("10001", "10001", "01010", "00100", "01010", "10001", "10001"),
    "Y": ("10001", "10001", "01010", "00100", "00100", "00100", "00100"),
    "Z": ("11111", "00001", "00010", "00100", "01000", "10000", "11111"),
    "0": ("01110", "10001", "10011", "10101", "11001", "10001", "01110"),
    "1": ("00100", "01100", "00100", "00100", "00100", "00100", "01110"),
    "2": ("01110", "10001", "00001", "00010", "00100", "01000", "11111"),
    "3": ("11110", "00001", "00001", "01110", "00001", "00001", "11110"),
    "4": ("00010", "00110", "01010", "10010", "11111", "00010", "00010"),
    "5": ("11111", "10000", "10000", "11110", "00001", "00001", "11110"),
    "6": ("01110", "10000", "10000", "11110", "10001", "10001", "01110"),
    "7": ("11111", "00001", "00010", "00100", "01000", "01000", "01000"),
    "8": ("01110", "10001", "10001", "01110", "10001", "10001", "01110"),
    "9": ("01110", "10001", "10001", "01111", "00001", "00001", "01110"),
    ".": ("00000", "00000", "00000", "00000", "00000", "01100", "01100"),
    ":": ("00000", "01100", "01100", "00000", "01100", "01100", "00000"),
    "=": ("00000", "00000", "11111", "00000", "11111", "00000", "00000"),
    "-": ("00000", "00000", "00000", "11111", "00000", "00000", "00000"),
    "_": ("00000", "00000", "00000", "00000", "00000", "00000", "11111"),
    "/": ("00001", "00010", "00100", "00100", "01000", "10000", "00000"),
    "|": ("00100", "00100", "00100", "00100", "00100", "00100", "00100"),
    "[": ("01110", "01000", "01000", "01000", "01000", "01000", "01110"),
    "]": ("01110", "00010", "00010", "00010", "00010", "00010", "01110"),
    "(": ("00110", "01000", "01000", "01000", "01000", "01000", "00110"),
    ")": ("01100", "00010", "00010", "00010", "00010", "00010", "01100"),
    ",": ("00000", "00000", "00000", "00000", "00110", "00010", "00100"),
    ">": ("10000", "01000", "00100", "00010", "00100", "01000", "10000"),
    " ": ("00000", "00000", "00000", "00000", "00000", "00000", "00000"),
}


def _draw_text_5x7(
    canvas: np.ndarray,
    text: str,
    x: int,
    y: int,
    color: tuple[int, int, int] = (230, 238, 245),
    scale: int = 2,
) -> None:
    height, width, _ = canvas.shape
    cursor_x = x
    step_x = 6 * scale
    for ch in text.upper():
        glyph = _GLYPHS_5X7.get(ch, _GLYPHS_5X7[" "])
        if cursor_x + 5 * scale > width:
            break
        for row_idx, row_bits in enumerate(glyph):
            py0 = y + row_idx * scale
            py1 = min(height, py0 + scale)
            if py0 >= height or py1 <= 0:
                continue
            for col_idx, bit in enumerate(row_bits):
                if bit != "1":
                    continue
                px0 = cursor_x + col_idx * scale
                px1 = min(width, px0 + scale)
                if px0 < width and px1 > 0:
                    canvas[max(0, py0) : py1, max(0, px0) : px1] = color
        cursor_x += step_x


def _resize_gray_to_panel(gray_01: np.ndarray) -> np.ndarray:
    src_h, src_w = gray_01.shape
    scale = min(DEPTH_PREVIEW_WIDTH / max(src_w, 1), DEPTH_PREVIEW_HEIGHT / max(src_h, 1))
    dst_w = max(1, int(round(src_w * scale)))
    dst_h = max(1, int(round(src_h * scale)))
    ys = np.clip(np.round(np.linspace(0, src_h - 1, dst_h)).astype(np.int64), 0, src_h - 1)
    xs = np.clip(np.round(np.linspace(0, src_w - 1, dst_w)).astype(np.int64), 0, src_w - 1)
    sampled = gray_01[np.ix_(ys, xs)]
    u8 = np.rint(np.clip(sampled, 0.0, 1.0) * 255.0).astype(np.uint8)
    panel = np.full((DEPTH_PREVIEW_HEIGHT, DEPTH_PREVIEW_WIDTH, 3), (14, 18, 24), dtype=np.uint8)
    off_x = (DEPTH_PREVIEW_WIDTH - dst_w) // 2
    off_y = (DEPTH_PREVIEW_HEIGHT - dst_h) // 2
    panel[off_y : off_y + dst_h, off_x : off_x + dst_w] = np.repeat(u8[..., None], 3, axis=2)
    return panel


def render_depth_previews(
    *,
    sequence: str,
    declared_reverse_z: Any,
    depth_files: dict[int, Any],
    read_depth_fn: Any,
    output_dir: Any,
    artifact_base_dir: Any = None,
    max_frames: int = DEPTH_PREVIEW_MAX_FRAMES,
) -> list[dict[str, Any]]:
    import os
    from pathlib import Path
    from .nss_diagnostics import _write_png

    if not depth_files or output_dir is None:
        return []

    sorted_frames = sorted(depth_files)
    if len(sorted_frames) <= max_frames:
        chosen = sorted_frames
    else:
        idxs = np.linspace(0, len(sorted_frames) - 1, max_frames)
        chosen = sorted({sorted_frames[int(round(i))] for i in idxs})

    out_root = Path(output_dir)
    base_root = Path(artifact_base_dir).resolve() if artifact_base_dir is not None else out_root.resolve()
    decl_str = (
        "TRUE" if declared_reverse_z is True
        else "FALSE" if declared_reverse_z is False
        else "MISSING/INVALID"
    )

    artifacts: list[dict[str, Any]] = []
    for frame_idx in chosen:
        depth = read_depth_fn(depth_files[frame_idx])
        if depth is None or depth.ndim != 2 or depth.size == 0:
            continue
        finite_mask = np.isfinite(depth)
        if not np.any(finite_mask):
            continue
        finite_vals = depth[finite_mask].astype(np.float64)
        d_min = float(np.min(finite_vals))
        d_max = float(np.max(finite_vals))
        p01, p99 = (float(v) for v in np.percentile(finite_vals, (1.0, 99.0)))

        safe_depth = np.where(finite_mask, depth.astype(np.float64), 0.0)
        raw_panel = _resize_gray_to_panel(np.clip(safe_depth, 0.0, 1.0))
        denom = max(p99 - p01, 1e-6)
        norm_panel = _resize_gray_to_panel(np.clip((safe_depth - p01) / denom, 0.0, 1.0))

        sep = np.full((DEPTH_PREVIEW_HEIGHT, 8, 3), (36, 46, 58), dtype=np.uint8)
        body = np.concatenate((raw_panel, sep, norm_panel), axis=1)
        total_w = body.shape[1]

        header = np.full((52, total_w, 3), (20, 26, 34), dtype=np.uint8)
        _draw_text_5x7(
            header,
            f"SEQ {sequence} FRAME {frame_idx:04d} | DECLARED REVERSEZ={decl_str} | MIN={d_min:.5f} MAX={d_max:.5f}",
            12,
            8,
            color=(125, 226, 209) if isinstance(declared_reverse_z, bool) else (245, 194, 107),
            scale=2,
        )
        _draw_text_5x7(
            header,
            f"LEFT: RAW [0..1] (0=BLACK 1=WHITE)   |   RIGHT: CONTRAST [P1={p01:.5f}..P99={p99:.5f}]",
            12,
            30,
            color=(196, 210, 224),
            scale=2,
        )

        footer = np.full((28, total_w, 3), (24, 32, 42), dtype=np.uint8)
        _draw_text_5x7(
            footer,
            "VISUAL CHECK: REVERSEZ=TRUE => NEAR BRIGHT / SKY DARK | REVERSEZ=FALSE => NEAR DARK / SKY BRIGHT",
            12,
            8,
            color=(235, 214, 148),
            scale=1,
        )

        composed = np.concatenate((header, body, footer), axis=0)
        png_path = out_root / f"frame_{frame_idx:04d}.png"
        _write_png(png_path, composed)

        try:
            rel_path = Path(os.path.relpath(png_path.resolve(), base_root)).as_posix()
        except (OSError, ValueError):
            rel_path = png_path.as_posix()

        artifacts.append({
            "kind": "depth_preview",
            "sequence": sequence,
            "frame": int(frame_idx),
            "path": rel_path,
            "declared_reverse_z": declared_reverse_z,
            "min": round(d_min, 6),
            "max": round(d_max, 6),
            "p01": round(p01, 6),
            "p99": round(p99, 6),
            "label": (
                f"Frame {frame_idx:04d} (declared ReverseZ={declared_reverse_z}, "
                f"raw [{d_min:.4g}, {d_max:.4g}])"
            ),
        })
    return artifacts
