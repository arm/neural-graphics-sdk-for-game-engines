# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

import itertools
import math
from dataclasses import dataclass
from typing import Any

import numpy as np


SIGN_PAIRS = ((1.0, 1.0), (1.0, -1.0), (-1.0, 1.0), (-1.0, -1.0))
MAX_EDGE_SAMPLES = 6000
MIN_EDGE_SAMPLES = 32
MIN_MOTION_PIXELS = 0.15
MIN_AGREEING_PAIRS = 2
MIN_WIN_FRACTION = 0.75
MAX_WINNING_ERROR_RATIO = 0.8
MIN_JITTER_PAIRS = 3
MIN_JITTER_CORRELATION = 0.85
MAX_JITTER_FIT_ERROR_PIXELS = 0.15
MIN_JITTER_VARIATION_PIXELS = 0.05
MAX_SHIFT_PIXELS = 1.25
ERROR_FLOOR = 1e-12


@dataclass
class MotionPair:
    previous_frame: int
    current_frame: int
    previous: np.ndarray
    current: np.ndarray
    motion: np.ndarray
    base_scale: tuple[float, float]
    previous_jitter: tuple[float, float]
    current_jitter: tuple[float, float]
    explicit_scale: bool
    target_size: tuple[int, int]
    ground_truth: np.ndarray | None = None
    jitter_previous: np.ndarray | None = None
    jitter_current: np.ndarray | None = None


def sample_points_bilinear(image: np.ndarray, x: np.ndarray, y: np.ndarray) -> np.ndarray:
    height, width = image.shape
    cx = np.clip(x, 0.0, float(width - 1))
    cy = np.clip(y, 0.0, float(height - 1))
    x0 = np.floor(cx).astype(np.int64)
    y0 = np.floor(cy).astype(np.int64)
    x1 = np.minimum(x0 + 1, width - 1)
    y1 = np.minimum(y0 + 1, height - 1)
    wx, wy = cx - x0, cy - y0
    top = image[y0, x0] * (1.0 - wx) + image[y0, x1] * wx
    bottom = image[y1, x0] * (1.0 - wx) + image[y1, x1] * wx
    return top * (1.0 - wy) + bottom * wy


def unjitter_signal(
    image: np.ndarray,
    jitter_xy: tuple[float, float],
    jitter_scale: tuple[float, float] = (1.0, 1.0),
) -> np.ndarray:
    jx = float(jitter_xy[0]) * float(jitter_scale[0])
    jy = float(jitter_xy[1]) * float(jitter_scale[1])
    if abs(jx) <= 1e-7 and abs(jy) <= 1e-7:
        return image
    height, width = image.shape
    y, x = np.mgrid[0:height, 0:width].astype(np.float32)
    return sample_points_bilinear(image, x - jx, y - jy)


def resize_signal(image: np.ndarray, shape: tuple[int, int]) -> np.ndarray:
    if image.shape == shape:
        return image
    height, width = shape
    source_height, source_width = image.shape
    if source_height % height == 0 and source_width % width == 0:
        return image.reshape(
            height, source_height // height, width, source_width // width
        ).mean(axis=(1, 3))
    y, x = np.meshgrid(
        (np.arange(height) + 0.5) * source_height / height - 0.5,
        (np.arange(width) + 0.5) * source_width / width - 0.5,
        indexing="ij",
    )
    return sample_points_bilinear(image, x, y)


def _edge_points(
    image: np.ndarray, sample_mask: np.ndarray | None = None,
) -> tuple[np.ndarray, np.ndarray]:
    if image.ndim != 2 or min(image.shape) < 4:
        return np.array([], dtype=int), np.array([], dtype=int)
    gy, gx = np.gradient(image)
    gradient = np.hypot(gx, gy)
    finite = np.isfinite(gradient) & np.isfinite(image)
    if sample_mask is not None:
        finite &= sample_mask
    finite[[0, -1], :] = False
    finite[:, [0, -1]] = False
    values = gradient[finite & (gradient > 1e-6)]
    if values.size < MIN_EDGE_SAMPLES:
        return np.array([], dtype=int), np.array([], dtype=int)
    threshold = max(float(np.percentile(values, 70)), 1e-6)
    y, x = np.nonzero(finite & (gradient >= threshold))
    if x.size > MAX_EDGE_SAMPLES:
        indices = np.linspace(0, x.size - 1, MAX_EDGE_SAMPLES, dtype=int)
        x, y = x[indices], y[indices]
    return y, x


def _warp_errors(
    previous: np.ndarray,
    current: np.ndarray,
    displacements: list[np.ndarray],
    sample_mask: np.ndarray | None = None,
) -> list[float | None]:
    y, x = _edge_points(current, sample_mask)
    if x.size < MIN_EDGE_SAMPLES:
        return [None] * len(displacements)
    height, width = current.shape
    coordinates = [(x + motion[y, x, 0], y + motion[y, x, 1]) for motion in displacements]
    masks = [
        np.isfinite(sx) & np.isfinite(sy)
        & (sx >= 0) & (sx < width - 1) & (sy >= 0) & (sy < height - 1)
        for sx, sy in coordinates
    ]
    viable = [mask.mean() >= 0.5 for mask in masks]
    common = np.isfinite(current[y, x])
    for mask, usable in zip(masks, viable):
        if usable:
            common &= mask
    if np.count_nonzero(common) < MIN_EDGE_SAMPLES:
        return [None] * len(displacements)
    errors: list[float | None] = []
    for (sx, sy), usable in zip(coordinates, viable):
        if not usable:
            errors.append(None)
            continue
        warped = sample_points_bilinear(previous, sx[common], sy[common])
        difference = warped - current[y[common], x[common]]
        errors.append(float(np.mean(np.square(difference))) if np.all(np.isfinite(difference)) else None)
    return errors


def estimate_pair_subpixel_shift(
    previous: np.ndarray, current: np.ndarray, motion_pixels: np.ndarray | None,
) -> tuple[float, float] | None:
    if previous.shape != current.shape or current.ndim != 2:
        return None
    sample_mask = None
    if motion_pixels is not None and motion_pixels.shape == (*current.shape, 2):
        static = np.linalg.norm(motion_pixels, axis=-1) < MIN_JITTER_VARIATION_PIXELS
        if np.count_nonzero(static) >= max(MIN_EDGE_SAMPLES, current.size // 10):
            sample_mask = static
    y, x = _edge_points(current, sample_mask)
    if x.size < MIN_EDGE_SAMPLES:
        return None
    height, width = current.shape
    if motion_pixels is None:
        bx, by = x.astype(float), y.astype(float)
    elif motion_pixels.shape == (*current.shape, 2):
        bx, by = x + motion_pixels[y, x, 0], y + motion_pixels[y, x, 1]
    else:
        return None
    valid = (
        np.isfinite(bx) & np.isfinite(by)
        & (bx >= MAX_SHIFT_PIXELS) & (bx < width - 1 - MAX_SHIFT_PIXELS)
        & (by >= MAX_SHIFT_PIXELS) & (by < height - 1 - MAX_SHIFT_PIXELS)
    )
    if np.count_nonzero(valid) < MIN_EDGE_SAMPLES:
        return None
    bx, by = bx[valid], by[valid]
    values = current[y[valid], x[valid]]
    best_x, best_y = 0.0, 0.0
    for radius, steps in ((MAX_SHIFT_PIXELS, 21), (0.15, 11)):
        best_error = math.inf
        center_x, center_y = best_x, best_y
        for dx in np.linspace(center_x - radius, center_x + radius, steps):
            for dy in np.linspace(center_y - radius, center_y + radius, steps):
                difference = values - sample_points_bilinear(previous, bx + dx, by + dy)
                if not np.all(np.isfinite(difference)):
                    continue
                error = float(np.mean(np.abs(difference)))
                if error < best_error:
                    best_error, best_x, best_y = error, float(dx), float(dy)
    if not math.isfinite(best_error) or max(abs(best_x), abs(best_y)) >= MAX_SHIFT_PIXELS:
        return None
    return best_x, best_y


def _axis_resolution(
    values: list[float], confirmed: list[bool], choices: list[list[float]],
) -> dict[str, Any]:
    return {
        "status": "confirmed" if all(confirmed) else "partially_confirmed" if any(confirmed) else "inconclusive",
        "value": values,
        "confirmed_axes": {"x": confirmed[0], "y": confirmed[1]},
        "candidates": [list(pair) for pair in itertools.product(*choices)],
    }


def _pre_resolve_static_or_gt_jitter_scale(pairs: list[MotionPair]) -> tuple[float, float]:
    if not pairs:
        return (1.0, 1.0)
    gt_shifts: list[tuple[float, float]] = []
    gt_jitter: list[tuple[float, float]] = []
    static_shifts: list[tuple[float, float]] = []
    static_deltas: list[ np.ndarray ] = []
    for pair in pairs:
        if pair.ground_truth is not None:
            gt_shift = estimate_pair_subpixel_shift(pair.ground_truth, pair.current, None)
            if gt_shift is not None:
                gt_shifts.append(gt_shift)
                gt_jitter.append(pair.current_jitter)
        scaled_mag = np.linalg.norm(pair.motion * np.asarray(pair.base_scale), axis=-1)
        if np.count_nonzero(scaled_mag < MIN_JITTER_VARIATION_PIXELS) >= max(MIN_EDGE_SAMPLES, pair.current.size // 10):
            zero_mv = np.where(scaled_mag[..., None] < MIN_JITTER_VARIATION_PIXELS, 0.0, np.ones_like(pair.motion))
            st_shift = estimate_pair_subpixel_shift(pair.previous, pair.current, zero_mv)
            if st_shift is not None:
                static_shifts.append(st_shift)
                static_deltas.append(np.asarray(pair.current_jitter) - pair.previous_jitter)
    resolved = [1.0, 1.0]
    for axis in (0, 1):
        gt_fit = _fit_jitter_axis(
            np.asarray([j[axis] for j in gt_jitter]),
            np.asarray([s[axis] for s in gt_shifts]),
        )
        if gt_fit["confirmed"]:
            resolved[axis] = float(gt_fit["scale"])
            continue
        st_fit = _fit_jitter_axis(
            np.asarray([d[axis] for d in static_deltas]),
            np.asarray([s[axis] for s in static_shifts]),
        )
        if st_fit["confirmed"]:
            resolved[axis] = float(st_fit["scale"])
    return (resolved[0], resolved[1])


def resolve_motion(
    pairs: list[MotionPair],
    *,
    reference_is_ground_truth: bool = False,
    declared_cancellation: bool = False,
) -> dict[str, Any]:
    candidates = list(SIGN_PAIRS)
    if pairs and not any(pair.explicit_scale for pair in pairs):
        first = pairs[0]
        if any(float(np.nanpercentile(np.abs(pair.motion), 95)) > 1.0 for pair in pairs):
            height, width = first.current.shape
            for magnitude in ((1.0, 1.0), (width / first.target_size[0], height / first.target_size[1])):
                for signs in SIGN_PAIRS:
                    candidate = tuple(sign * size / base for sign, size, base in zip(signs, magnitude, first.base_scale))
                    if candidate not in candidates:
                        candidates.append(candidate)

    pre_jitter_scale = (
        _pre_resolve_static_or_gt_jitter_scale(pairs)
        if not reference_is_ground_truth and not declared_cancellation
        else (1.0, 1.0)
    )
    scores: list[list[float]] = [[] for _ in candidates]
    ground_truth_scores: list[list[float]] = [[] for _ in candidates]
    pair_rows: list[dict[str, Any]] = []
    medians: list[list[float]] = []
    for pair in pairs:
        scaled = pair.motion * np.asarray(pair.base_scale)
        displacements = [scaled * candidate for candidate in candidates]
        active_mask = np.linalg.norm(scaled, axis=-1) >= MIN_MOTION_PIXELS
        raw_errors = _warp_errors(
            pair.previous, pair.current, [np.zeros_like(scaled), *displacements],
            active_mask,
        )
        errors = raw_errors
        prev_for_gt = pair.previous
        if (
            not reference_is_ground_truth
            and not declared_cancellation
            and (pair.previous_jitter != (0.0, 0.0) or pair.current_jitter != (0.0, 0.0))
        ):
            prev_unjit = unjitter_signal(pair.previous, pair.previous_jitter, pre_jitter_scale)
            curr_unjit = unjitter_signal(pair.current, pair.current_jitter, pre_jitter_scale)
            unjit_errors = _warp_errors(
                prev_unjit, curr_unjit, [np.zeros_like(scaled), *displacements],
                active_mask,
            )
            valid_unjit = [e for e in unjit_errors[1:] if e is not None]
            valid_raw = [e for e in raw_errors[1:] if e is not None]
            if valid_unjit and (not valid_raw or min(valid_unjit) <= min(valid_raw)):
                errors = unjit_errors
                prev_for_gt = prev_unjit
        gt_errors = (
            _warp_errors(prev_for_gt, pair.ground_truth, displacements)
            if pair.ground_truth is not None else errors[1:] if reference_is_ground_truth
            else [None] * len(candidates)
        )
        for index, error in enumerate(gt_errors):
            if error is not None:
                ground_truth_scores[index].append(-10.0 * math.log10(max(error, ERROR_FLOOR)))
        baseline = errors[0]
        row = []
        for index, error in enumerate(errors[1:]):
            ratio = error / max(baseline, ERROR_FLOOR) if error is not None and baseline is not None else None
            if ratio is not None:
                scores[index].append(ratio)
            row.append(ratio)
        finite_motion = scaled[np.all(np.isfinite(scaled), axis=-1)]
        median = np.median(finite_motion, axis=0).tolist() if finite_motion.size else [0.0, 0.0]
        medians.append(median)
        pair_rows.append({
            "previous_frame": pair.previous_frame, "frame": pair.current_frame,
            "zero_motion_mse": baseline, "candidate_error_ratios": row,
            "spatial_median_motion_pixels": median,
        })
    means = [float(np.mean(values)) if len(values) >= MIN_AGREEING_PAIRS else math.inf for values in scores]
    best_index = min(range(len(candidates)), key=lambda index: means[index])
    best = candidates[best_index]
    confirmed = [False, False]
    axis_evidence = []
    for axis in (0, 1):
        alternative = min(
            (means[index] for index, candidate in enumerate(candidates) if candidate[axis] != best[axis]),
            default=math.inf,
        )
        comparisons = [
            row["candidate_error_ratios"] for row in pair_rows
            if row["candidate_error_ratios"][best_index] is not None
        ]
        wins = sum(
            all(values[best_index] < value for index, value in enumerate(values)
                if value is not None and candidates[index][axis] != best[axis])
            for values in comparisons
        )
        activity = []
        for pair in pairs:
            magnitude = np.abs(pair.motion[..., axis] * pair.base_scale[axis] * best[axis])
            active = magnitude[np.isfinite(magnitude) & (magnitude >= MIN_MOTION_PIXELS)]
            if active.size >= MIN_EDGE_SAMPLES:
                activity.append(float(np.median(active)))
        confirmed[axis] = bool(
            len(comparisons) >= MIN_AGREEING_PAIRS
            and activity and float(np.median(activity)) >= MIN_MOTION_PIXELS
            and means[best_index] < MAX_WINNING_ERROR_RATIO
            and means[best_index] < MAX_WINNING_ERROR_RATIO * alternative
            and wins / len(comparisons) >= MIN_WIN_FRACTION
        )
        axis_evidence.append({
            "axis": "xy"[axis], "confirmed": confirmed[axis],
            "median_motion_pixels": float(np.median(activity)) if activity else None,
            "win_fraction": wins / len(comparisons) if comparisons else None,
            "alternative_error_ratio": alternative if math.isfinite(alternative) else None,
        })

    compatible = [
        candidate for candidate in candidates
        if all(not confirmed[axis] or candidate[axis] == best[axis] for axis in (0, 1))
    ]
    values = list(best) if any(confirmed) else [1.0, 1.0]
    result = _axis_resolution(
        values, confirmed,
        [[values[axis]] if confirmed[axis] else [1.0, -1.0] for axis in (0, 1)],
    )
    result["candidates"] = [list(candidate) for candidate in compatible]
    result.update({
        "scale_semantics": "config multiplier of each frame's MotionVectorScale (default: -render size)",
        "recommended_motion_vector_scale": [
            value * base for value, base in zip(values, pairs[0].base_scale)
        ] if pairs else None,
        "sampled_frame_pairs": len(pairs),
        "candidate_scores": [
            {"multiplier": list(candidate), "mean_error_ratio": mean if math.isfinite(mean) else None,
             "usable_pairs": len(values), "ground_truth_luma_psnr": float(np.mean(gt)) if gt else None}
            for candidate, mean, values, gt in zip(candidates, means, scores, ground_truth_scores)
        ],
        "axes": axis_evidence,
        "evidence": pair_rows,
        "constant_bias_suspect": bool(
            len(medians) >= MIN_AGREEING_PAIRS
            and all(math.hypot(*median) >= MIN_MOTION_PIXELS for median in medians)
            and math.isfinite(means[best_index]) and means[best_index] > 1.0 / MAX_WINNING_ERROR_RATIO
        ),
    })
    if pairs and all(not np.any(pair.motion) for pair in pairs):
        result["candidates"] = [[1.0, 1.0]]
        result["reason"] = "All sampled vectors are zero; scale/sign candidates are exactly equivalent."
    return result


def _fit_jitter_axis(metadata: np.ndarray, observed: np.ndarray) -> dict[str, Any]:
    result: dict[str, Any] = {"confirmed": False, "scale": 1.0, "signed_correlation": None}
    if len(metadata) < MIN_JITTER_PAIRS or float(np.std(metadata)) < MIN_JITTER_VARIATION_PIXELS:
        return result
    slope = float(np.dot(metadata, observed) / np.dot(metadata, metadata))
    correlation = (
        float(np.corrcoef(metadata, observed)[0, 1])
        if float(np.std(observed)) > ERROR_FLOOR else 0.0
    )
    magnitudes = (0.5, 1.0, 2.0)
    magnitude = min(magnitudes, key=lambda value: abs(abs(slope) - value))
    scale = math.copysign(magnitude, slope)
    error = float(np.sqrt(np.mean(np.square(observed - metadata * scale))))
    alternative_error = float(np.sqrt(np.mean(np.square(observed + metadata * scale))))
    result.update({
        "scale": scale, "fitted_scale": slope, "signed_correlation": correlation,
        "residual_pixels": error, "opposite_sign_residual_pixels": alternative_error,
        "confirmed": bool(
            abs(correlation) >= MIN_JITTER_CORRELATION
            and abs(abs(slope) - magnitude) <= magnitude * 0.25
            and error <= MAX_JITTER_FIT_ERROR_PIXELS
            and error < MAX_WINNING_ERROR_RATIO * alternative_error
        ),
    })
    return result


def motion_compensation_supported(
    pairs: list[MotionPair], motion_resolution: dict[str, Any],
) -> bool:
    return bool(pairs) and all(
        motion_resolution["confirmed_axes"]["xy"[axis]] or all(
            float(np.max(np.abs(
                pair.motion[..., axis] * pair.base_scale[axis] * motion_resolution["value"][axis]
            ))) < MIN_MOTION_PIXELS for pair in pairs
        ) for axis in (0, 1)
    )


STATIC_MOTION_EPSILON_PIXELS = 0.02


def _resolve_unjittered_reference_jitter(
    pairs: list[MotionPair],
    motion_resolution: dict[str, Any],
    declared_cancellation: bool,
) -> tuple[dict[str, Any], dict[str, Any]]:
    if pairs and all(pair.previous_jitter == pair.current_jitter == (0.0, 0.0) for pair in pairs):
        return (
            {
                **_axis_resolution([1.0, 1.0], [True, True], [[1.0], [1.0]]),
                "reason": "NFRU presentColor is unjittered and metadata jitter offsets are zero.",
            },
            {
                "status": "confirmed",
                "value": False,
                "candidates": [False],
                "reason": "The supplied jitter delta is identically zero.",
            },
        )

    motion_ok = motion_compensation_supported(pairs, motion_resolution)
    neg_shifts: list[tuple[float, float]] = []
    shift_deltas: list[np.ndarray] = []
    all_sign_comparisons: list[list[float]] = []

    if motion_ok:
        for pair in pairs:
            scaled = pair.motion * np.asarray(pair.base_scale) * motion_resolution["value"]
            delta = np.asarray(pair.current_jitter) - np.asarray(pair.previous_jitter)
            mv_shift = estimate_pair_subpixel_shift(pair.previous, pair.current, scaled)
            if mv_shift is not None:
                neg_shifts.append((-mv_shift[0], -mv_shift[1]))
                shift_deltas.append(delta)
            if np.linalg.norm(delta) >= MIN_JITTER_VARIATION_PIXELS:
                disps = [scaled, *(scaled - delta * np.asarray(signs) for signs in SIGN_PAIRS)]
                errs = _warp_errors(pair.previous, pair.current, disps)
                if all(err is not None for err in errs):
                    all_sign_comparisons.append([float(err) for err in errs if err is not None])

        axes = []
        values, confirmed = [], []
        for axis in (0, 1):
            fit = _fit_jitter_axis(
                np.asarray([d[axis] for d in shift_deltas]),
                np.asarray([s[axis] for s in neg_shifts]),
            )
            axes.append({"axis": "xy"[axis], "reference": "unjittered color motion residual", **fit})
            confirmed.append(bool(fit["confirmed"]))
            values.append(float(fit["scale"]) if fit["confirmed"] else 1.0)

        if all(confirmed):
            pair_two: list[list[float]] = []
            for pair in pairs:
                scaled = pair.motion * np.asarray(pair.base_scale) * motion_resolution["value"]
                delta = (np.asarray(pair.current_jitter) - np.asarray(pair.previous_jitter)) * np.asarray(values)
                if np.linalg.norm(delta) < MIN_JITTER_VARIATION_PIXELS:
                    continue
                errs = _warp_errors(pair.previous, pair.current, [scaled, scaled - delta])
                if errs[0] is not None and errs[1] is not None:
                    pair_two.append([errs[0], errs[1]])
            if len(pair_two) >= MIN_JITTER_PAIRS:
                mean_raw, mean_cancel = np.mean(pair_two, axis=0)
                wins_cancel = sum(row[1] < row[0] for row in pair_two) / len(pair_two)
                if mean_cancel < MAX_WINNING_ERROR_RATIO * mean_raw and wins_cancel >= MIN_WIN_FRACTION:
                    jitter_res = _axis_resolution(values, [True, True], [[values[0]], [values[1]]])
                    jitter_res.update({
                        "axes": axes,
                        "sampled_frame_pairs": len(neg_shifts),
                        "reason": "Motion vectors include camera jitter matching metadata offsets on unjittered color.",
                    })
                    return (
                        jitter_res,
                        {
                            "status": "confirmed",
                            "value": True,
                            "candidates": [True],
                            "reason": "Subtracting scaled camera jitter from motion vectors reduces unjittered color warp error.",
                            "evidence": {
                                "uncancelled_mse": float(mean_raw),
                                "cancelled_mse": float(mean_cancel),
                                "win_fraction": wins_cancel,
                                "sampled_frame_pairs": len(pair_two),
                            },
                        },
                    )

        if len(all_sign_comparisons) >= MIN_JITTER_PAIRS:
            means = np.mean(all_sign_comparisons, axis=0)
            mean_raw = float(means[0])
            best_cancel_mean = float(np.min(means[1:]))
            wins_raw = min(
                sum(row[0] < row[idx] for row in all_sign_comparisons) / len(all_sign_comparisons)
                for idx in range(1, len(SIGN_PAIRS) + 1)
            )
            if mean_raw < MAX_WINNING_ERROR_RATIO * best_cancel_mean and wins_raw >= MIN_WIN_FRACTION:
                return (
                    {
                        **_axis_resolution([1.0, 1.0], [True, True], [[1.0], [1.0]]),
                        "sampled_frame_pairs": len(all_sign_comparisons),
                        "reason": "NFRU presentColor is unjittered and MotionVectorsJitterCancellation is disabled.",
                    },
                    {
                        "status": "confirmed",
                        "value": False,
                        "candidates": [False],
                        "reason": "Unjittered color aligns with raw motion vectors better than any jitter-cancelled hypothesis.",
                        "evidence": {
                            "uncancelled_mse": mean_raw,
                            "cancelled_mse": best_cancel_mean,
                            "win_fraction": wins_raw,
                            "sampled_frame_pairs": len(all_sign_comparisons),
                        },
                    },
                )

    # Static zero-motion check: 0 * (+/-1) == 0 is invariant to unresolved MotionVectorScale signs.
    static_comparisons: list[list[float]] = []
    for pair in pairs:
        delta = np.asarray(pair.current_jitter) - np.asarray(pair.previous_jitter)
        if np.linalg.norm(delta) < MIN_JITTER_VARIATION_PIXELS:
            continue
        static_mask = np.linalg.norm(pair.motion * np.asarray(pair.base_scale), axis=-1) < STATIC_MOTION_EPSILON_PIXELS
        if np.count_nonzero(static_mask) < max(MIN_EDGE_SAMPLES, pair.current.size // 10):
            continue
        zero_disp = np.zeros_like(pair.motion)
        disps = [zero_disp, *(np.broadcast_to(-delta * np.asarray(signs), zero_disp.shape) for signs in SIGN_PAIRS)]
        errs = _warp_errors(pair.previous, pair.current, disps, sample_mask=static_mask)
        if all(err is not None for err in errs):
            static_comparisons.append([float(err) for err in errs if err is not None])

    if len(static_comparisons) >= MIN_JITTER_PAIRS:
        means = np.mean(static_comparisons, axis=0)
        mean_raw = float(means[0])
        best_cancel_mean = float(np.min(means[1:]))
        wins_raw = min(
            sum(row[0] < row[idx] for row in static_comparisons) / len(static_comparisons)
            for idx in range(1, len(SIGN_PAIRS) + 1)
        )
        if mean_raw < MAX_WINNING_ERROR_RATIO * best_cancel_mean and wins_raw >= MIN_WIN_FRACTION:
            return (
                {
                    **_axis_resolution([1.0, 1.0], [True, True], [[1.0], [1.0]]),
                    "sampled_frame_pairs": len(static_comparisons),
                    "reason": "NFRU presentColor is unjittered and MotionVectorsJitterCancellation is disabled.",
                },
                {
                    "status": "confirmed",
                    "value": False,
                    "candidates": [False],
                    "reason": "Static unjittered background has zero motion vectors despite non-zero metadata jitter deltas.",
                    "evidence": {
                        "uncancelled_mse": mean_raw,
                        "cancelled_mse": best_cancel_mean,
                        "win_fraction": wins_raw,
                        "sampled_frame_pairs": len(static_comparisons),
                    },
                },
            )

    return (
        {
            **_axis_resolution([1.0, 1.0], [False, False], [[1.0], [1.0]]),
            "reason": (
                "NFRU consumes unjittered presentColor; JitterScale is unused when "
                "MotionVectorsJitterCancellation=false and could not be resolved from motion vectors."
            ),
        },
        {
            "status": "inconclusive",
            "value": declared_cancellation,
            "candidates": [declared_cancellation, not declared_cancellation],
            "reason": "Motion-vector alignment evidence on unjittered color is insufficient to separate raw vs. jitter-cancelled vectors.",
        },
    )


def resolve_jitter(
    pairs: list[MotionPair],
    motion_resolution: dict[str, Any],
    authenticity: dict[str, Any] | None,
    declared_cancellation: bool,
    *,
    reference_is_unjittered: bool = False,
) -> tuple[dict[str, Any], dict[str, Any]]:
    if reference_is_unjittered:
        return _resolve_unjittered_reference_jitter(pairs, motion_resolution, declared_cancellation)
    if (
        authenticity
        and authenticity["declared_state"] == authenticity["observed_pixel_state"] == "unjittered"
        and not authenticity.get("assumed_motion_scale_axes")
    ):
        return (
            {**_axis_resolution([1.0, 1.0], [True, True], [[1.0], [1.0]]),
             "reason": "Zero metadata jitter independently agrees with unjittered pixels."},
            {"status": "confirmed", "value": False, "candidates": [False],
             "reason": "No camera jitter needs cancellation."},
        )
    if pairs and all(pair.previous_jitter == pair.current_jitter == (0.0, 0.0) for pair in pairs):
        return (
            {**_axis_resolution([1.0, 1.0], [False, False], [[1.0], [1.0]]),
             "reason": "Without independent pixel confirmation, zero supplied offsets still make all jitter scales exactly equivalent."},
            {"status": "confirmed", "value": False, "candidates": [False],
             "reason": "The supplied jitter delta is identically zero."},
        )
    motion_ok = motion_compensation_supported(pairs, motion_resolution)
    shifts, deltas, gt_shifts, gt_jitter, st_shifts, st_deltas = [], [], [], [], [], []
    temporal_scores: list[list[float | None]] = []
    gt_scores: list[list[float | None]] = []
    for pair in pairs:
        scaled = pair.motion * np.asarray(pair.base_scale) * motion_resolution["value"]
        previous = pair.jitter_previous if pair.jitter_previous is not None else pair.previous
        current = pair.jitter_current if pair.jitter_current is not None else pair.current
        shift = estimate_pair_subpixel_shift(previous, current, scaled)
        delta = np.asarray(pair.current_jitter) - pair.previous_jitter
        if shift is not None:
            shifts.append(shift)
            deltas.append(delta)
        static_mask = np.linalg.norm(pair.motion * np.asarray(pair.base_scale), axis=-1) < STATIC_MOTION_EPSILON_PIXELS
        if motion_ok and np.linalg.norm(delta) >= MIN_JITTER_VARIATION_PIXELS:
            for cand_signs in SIGN_PAIRS:
                static_mask = static_mask | (
                    np.linalg.norm(scaled - delta * np.asarray(cand_signs), axis=-1) < STATIC_MOTION_EPSILON_PIXELS
                )
        if np.count_nonzero(static_mask) >= max(MIN_EDGE_SAMPLES, current.size // 10):
            zero_on_static = np.where(static_mask[..., None], 0.0, np.ones_like(scaled))
            st_shift = estimate_pair_subpixel_shift(previous, current, zero_on_static)
            if st_shift is not None:
                st_shifts.append(st_shift)
                st_deltas.append(delta)
        temporal_scores.append(_warp_errors(previous, current, [scaled + delta * signs for signs in SIGN_PAIRS]))
        if pair.ground_truth is not None:
            gt_shift = estimate_pair_subpixel_shift(pair.ground_truth, pair.current, None)
            if gt_shift is not None:
                gt_shifts.append(gt_shift)
                gt_jitter.append(pair.current_jitter)
            jitter = np.asarray(pair.current_jitter)
            gt_scores.append(_warp_errors(
                pair.current, pair.ground_truth,
                [np.broadcast_to(-jitter * signs, (*pair.current.shape, 2)) for signs in SIGN_PAIRS],
            ))

    axes = []
    values, confirmed = [], []
    for axis in (0, 1):
        fit = _fit_jitter_axis(
            np.asarray([delta[axis] for delta in deltas]),
            np.asarray([shift[axis] for shift in shifts]),
        )
        if not motion_resolution["confirmed_axes"]["xy"[axis]]:
            activity = [np.max(np.abs(pair.motion[..., axis] * pair.base_scale[axis])) for pair in pairs]
            if not activity or max(activity) >= MIN_MOTION_PIXELS:
                fit["confirmed"] = False
        reference = "motion-compensated temporal displacement"
        gt_fit = _fit_jitter_axis(
            np.asarray([jitter[axis] for jitter in gt_jitter]),
            np.asarray([shift[axis] for shift in gt_shifts]),
        )
        st_fit = _fit_jitter_axis(
            np.asarray([delta[axis] for delta in st_deltas]),
            np.asarray([shift[axis] for shift in st_shifts]),
        )
        if gt_fit["confirmed"]:
            fit, reference = gt_fit, "independent downsampled ground truth"
        elif not fit["confirmed"] and st_fit["confirmed"]:
            fit, reference = st_fit, "static pixel displacement"
        axes.append({"axis": "xy"[axis], "reference": reference, **fit})
        confirmed.append(fit["confirmed"])
        values.append(fit["scale"] if fit["confirmed"] else 1.0)

    jitter_result = _axis_resolution(
        values, confirmed,
        [[values[axis]] if confirmed[axis] else [1.0, -1.0] for axis in (0, 1)],
    )
    sign_scores = []
    for index, signs in enumerate(SIGN_PAIRS):
        scores = [row[index] for row in temporal_scores if row[index] is not None]
        gt = [row[index] for row in gt_scores if row[index] is not None]
        sign_scores.append({
            "jitter_scale": list(signs),
            "mean_mse": float(np.mean(scores)) if scores else None,
            "ground_truth_luma_psnr": -10.0 * math.log10(max(float(np.mean(gt)), ERROR_FLOOR)) if gt else None,
        })
    jitter_result.update({
        "axes": axes, "sampled_frame_pairs": max(len(shifts), len(st_shifts)), "temporal_sign_scores": sign_scores,
    })
    cancellation: dict[str, Any] = {
        "status": "inconclusive", "value": declared_cancellation,
        "candidates": [declared_cancellation, not declared_cancellation],
        "reason": "Insufficient static-background, ground-truth, or confirmed motion evidence to separate camera jitter from scene motion.",
    }
    if all(confirmed) and motion_ok:
        comparisons = []
        for pair in pairs:
            scaled = pair.motion * np.asarray(pair.base_scale) * motion_resolution["value"]
            delta = (np.asarray(pair.current_jitter) - pair.previous_jitter) * values
            previous = pair.jitter_previous if pair.jitter_previous is not None else pair.previous
            current = pair.jitter_current if pair.jitter_current is not None else pair.current
            errors = _warp_errors(previous, current, [scaled + delta, scaled])
            if all(error is not None for error in errors) and np.linalg.norm(delta) >= MIN_JITTER_VARIATION_PIXELS:
                comparisons.append(errors)
        if len(comparisons) >= MIN_JITTER_PAIRS:
            means = np.mean(comparisons, axis=0)
            winner = int(np.argmin(means))
            wins = sum(row[winner] < row[1 - winner] for row in comparisons) / len(comparisons)
            independent = all(
                axis["reference"] in ("independent downsampled ground truth", "static pixel displacement")
                for axis in axes
            )
            if (
                means[winner] < MAX_WINNING_ERROR_RATIO * means[1 - winner]
                and wins >= MIN_WIN_FRACTION and (winner == 0 or independent)
            ):
                value = bool(winner)
                cancellation.update({
                    "status": "confirmed", "value": value, "candidates": [value],
                    "reason": "Raw/cancelled motion hypotheses have consistent, separated pixel residuals.",
                })
            cancellation["evidence"] = {
                "uncancelled_mse": float(means[0]), "cancelled_mse": float(means[1]),
                "win_fraction": wins, "sampled_frame_pairs": len(comparisons),
            }
    return jitter_result, cancellation


def build_replay_recommendation(parameters: dict[str, Any]) -> dict[str, Any]:
    config_keys = {
        "motion_vector_scale": "MotionVectorScale",
        "jitter_scale": "JitterScale",
        "reverse_z": "ReverseZ",
        "flip_depth": "FlipDepth",
        "motion_vectors_jitter_cancellation": "MotionVectorsJitterCancellation",
        "transpose_view_projection": "TransposeViewProjectionOnLoad",
        "tonemap": "Tonemap",
    }
    active = [
        (name, key)
        for name, key in config_keys.items()
        if isinstance(parameters.get(name), dict) and parameters[name].get("value") is not None
    ]
    return {
        "parameters": {
            name: {key: value for key, value in parameter.items()
                   if key in ("status", "value", "candidates", "confirmed_axes", "reason", "input_color_space")}
            for name, parameter in parameters.items()
            if isinstance(parameter, dict)
        },
        "resolved_config": {
            key: parameters[name]["value"] for name, key in active
            if parameters[name]["status"] == "confirmed"
        },
        "recommended_variants": [
            dict(zip((key for _, key in active), values))
            for values in itertools.product(*(parameters[name]["candidates"] for name, _ in active))
        ],
    }


MIN_PRECISION_SMOOTH_PAIRS = 512
MIN_SMOOTH_PATCH_SPAN_PIXELS = 0.05
MAX_SMOOTH_PATCH_SPAN_PIXELS = 8.0
MIN_ACTIVE_MOTION_FOR_PRECISION = 0.20
PLATEAU_ZERO_EPSILON_PIXELS = 1e-4
COARSE_QUANTIZATION_STEP_PIXELS = 0.15
SEVERE_QUANTIZATION_STEP_PIXELS = 0.50
MIN_STAIRCASE_PLATEAU_RATIO = 0.45
MAX_LATTICE_FRACTIONAL_RESIDUAL = 0.12


def _separable_window_span(field_2d: np.ndarray, window: int) -> np.ndarray:
    height, width = field_2d.shape
    pad = window - 1
    if height < window or width < window:
        return np.zeros((0, 0), dtype=np.float64)
    h_max = field_2d[:, 0 : width - pad].copy()
    h_min = h_max.copy()
    for dx in range(1, window):
        sl = field_2d[:, dx : width - pad + dx]
        np.maximum(h_max, sl, out=h_max)
        np.minimum(h_min, sl, out=h_min)
    v_max = h_max[0 : height - pad, :].copy()
    v_min = h_min[0 : height - pad, :].copy()
    for dy in range(1, window):
        np.maximum(v_max, h_max[dy : height - pad + dy, :], out=v_max)
        np.minimum(v_min, h_min[dy : height - pad + dy, :], out=v_min)
    v_max -= v_min
    return v_max


def _window_span_5x5(field_2d: np.ndarray) -> np.ndarray:
    return _separable_window_span(field_2d, 5)


def _window_span_3x3(field_2d: np.ndarray) -> np.ndarray:
    height, width = field_2d.shape
    if height < 5 or width < 5:
        return np.zeros((0, 0), dtype=np.float64)
    return _separable_window_span(field_2d[1 : height - 1, 1 : width - 1], 3)


def analyze_motion_precision(
    sampled_fields: list[tuple[int, np.ndarray, tuple[float, float], np.ndarray | None]],
) -> dict[str, Any]:
    if not sampled_fields:
        return {
            "status": "insufficient_gradient",
            "sampled_frames": 0,
            "quantum_render_pixels": None,
            "plateau_ratio": None,
            "estimated_effective_bits": None,
            "axes": [],
            "reason": "No readable motion-vector frames were available for precision analysis.",
        }

    axis_diffs: list[list[np.ndarray]] = [[], []]
    axis_full_scales: list[list[float]] = [[], []]
    sampled_frame_indices: list[int] = []

    for frame_idx, motion_raw, scale_xy, depth in sampled_fields:
        if motion_raw.ndim != 3 or motion_raw.shape[2] != 2:
            continue
        height, width, _ = motion_raw.shape
        if height < 8 or width < 8:
            continue
        abs_sx = abs(float(scale_xy[0]))
        abs_sy = abs(float(scale_xy[1]))
        if abs_sx <= 0.0 or abs_sy <= 0.0 or not (math.isfinite(abs_sx) and math.isfinite(abs_sy)):
            continue

        vx = motion_raw[..., 0].astype(np.float64) * abs_sx
        vy = motion_raw[..., 1].astype(np.float64) * abs_sy
        finite = np.isfinite(vx) & np.isfinite(vy)
        if not np.all(finite):
            vx = np.where(finite, vx, 0.0)
            vy = np.where(finite, vy, 0.0)

        mag_interior = np.hypot(vx[2 : height - 2, 2 : width - 2], vy[2 : height - 2, 2 : width - 2])
        finite_interior = finite[2 : height - 2, 2 : width - 2]
        smooth_depth = np.ones_like(finite_interior, dtype=bool)
        if depth is not None and depth.shape == (height, width):
            finite_depth = depth[np.isfinite(depth)]
            if finite_depth.size >= 64:
                d_p1, d_p99 = np.percentile(finite_depth, (1.0, 99.0))
                d_tol = max(0.02 * float(d_p99 - d_p1), 1e-4)
                d_safe = np.where(np.isfinite(depth), depth.astype(np.float64), 0.0)
                smooth_depth = (
                    np.isfinite(depth[2 : height - 2, 2 : width - 2])
                    & (_window_span_3x3(d_safe) <= d_tol)
                )

        sampled_frame_indices.append(int(frame_idx))
        axis_full_scales[0].append(abs_sx)
        axis_full_scales[1].append(abs_sy)

        for axis_idx, (comp, abs_scale) in enumerate(((vx, abs_sx), (vy, abs_sy))):
            span_5x5 = _window_span_5x5(comp)
            max_span_px = max(MAX_SMOOTH_PATCH_SPAN_PIXELS, 0.03 * abs_scale)
            varying_mask = (
                finite_interior
                & smooth_depth
                & (mag_interior >= MIN_ACTIVE_MOTION_FOR_PRECISION)
                & (span_5x5 > MIN_SMOOTH_PATCH_SPAN_PIXELS)
                & (span_5x5 <= max_span_px)
            )
            if not np.any(varying_mask):
                continue
            comp_int = comp[2 : height - 2, 2 : width - 2]
            dh_mask = varying_mask[:, :-1] & varying_mask[:, 1:]
            dv_mask = varying_mask[:-1, :] & varying_mask[1:, :]
            if np.any(dh_mask):
                axis_diffs[axis_idx].append(np.abs(comp_int[:, 1:] - comp_int[:, :-1])[dh_mask])
            if np.any(dv_mask):
                axis_diffs[axis_idx].append(np.abs(comp_int[1:, :] - comp_int[:-1, :])[dv_mask])

    axes_summary: list[dict[str, Any]] = []
    triggered_quanta: list[float] = []
    any_sufficient = False

    for axis_idx, axis_name in enumerate("xy"):
        if not axis_diffs[axis_idx]:
            axes_summary.append({
                "axis": axis_name,
                "status": "insufficient_gradient",
                "smooth_neighbor_pairs": 0,
                "quantum_render_pixels": None,
                "plateau_ratio": None,
                "lattice_residual": None,
                "estimated_effective_bits": None,
            })
            continue
        diffs = np.concatenate(axis_diffs[axis_idx])
        pair_count = int(diffs.size)
        if pair_count < MIN_PRECISION_SMOOTH_PAIRS:
            axes_summary.append({
                "axis": axis_name,
                "status": "insufficient_gradient",
                "smooth_neighbor_pairs": pair_count,
                "quantum_render_pixels": None,
                "plateau_ratio": None,
                "lattice_residual": None,
                "estimated_effective_bits": None,
            })
            continue

        any_sufficient = True
        plateau_ratio = float(np.mean(diffs <= PLATEAU_ZERO_EPSILON_PIXELS))
        nonzero = diffs[diffs > PLATEAU_ZERO_EPSILON_PIXELS]
        if nonzero.size < 64:
            axes_summary.append({
                "axis": axis_name,
                "status": "insufficient_gradient",
                "smooth_neighbor_pairs": pair_count,
                "quantum_render_pixels": None,
                "plateau_ratio": round(plateau_ratio, 4),
                "lattice_residual": None,
                "estimated_effective_bits": None,
            })
            continue

        p15 = float(np.percentile(nonzero, 15.0))
        cluster = nonzero[(nonzero >= 0.75 * p15) & (nonzero <= 1.35 * p15)]
        quantum_px = float(np.median(cluster)) if cluster.size >= 8 else p15
        ratios = nonzero / max(quantum_px, 1e-12)
        nearest_int = np.maximum(1.0, np.rint(ratios))
        lattice_residual = float(np.median(np.abs(ratios - nearest_int)))
        median_scale = float(np.median(axis_full_scales[axis_idx])) if axis_full_scales[axis_idx] else 1.0
        quantum_raw = quantum_px / max(median_scale, 1e-12)
        est_bits = (
            round(math.log2(max(2.0 * median_scale / max(quantum_px, 1e-12), 2.0)), 2)
            if quantum_px > 0.0 else None
        )

        is_quantized = (
            quantum_px >= COARSE_QUANTIZATION_STEP_PIXELS
            and plateau_ratio >= MIN_STAIRCASE_PLATEAU_RATIO
            and lattice_residual <= MAX_LATTICE_FRACTIONAL_RESIDUAL
        )
        if is_quantized and quantum_px >= SEVERE_QUANTIZATION_STEP_PIXELS:
            ax_status = "severe_quantization"
            triggered_quanta.append(quantum_px)
        elif is_quantized:
            ax_status = "coarse_quantization"
            triggered_quanta.append(quantum_px)
        else:
            ax_status = "sufficient"

        axes_summary.append({
            "axis": axis_name,
            "status": ax_status,
            "smooth_neighbor_pairs": pair_count,
            "quantum_raw": round(quantum_raw, 8),
            "quantum_render_pixels": round(quantum_px, 4),
            "plateau_ratio": round(plateau_ratio, 4),
            "lattice_residual": round(lattice_residual, 4),
            "estimated_effective_bits": est_bits,
        })

    if any(ax["status"] == "severe_quantization" for ax in axes_summary):
        overall_status = "severe_quantization"
    elif any(ax["status"] == "coarse_quantization" for ax in axes_summary):
        overall_status = "coarse_quantization"
    elif any_sufficient:
        overall_status = "sufficient"
    else:
        overall_status = "insufficient_gradient"

    quanta_list = [ax["quantum_render_pixels"] for ax in axes_summary]
    plateaus = [ax["plateau_ratio"] for ax in axes_summary if ax["plateau_ratio"] is not None]
    bits_list = [ax["estimated_effective_bits"] for ax in axes_summary if ax["estimated_effective_bits"] is not None]

    return {
        "status": overall_status,
        "sampled_frames": len(sampled_frame_indices),
        "quantum_render_pixels": quanta_list if any(q is not None for q in quanta_list) else None,
        "max_triggered_quantum_pixels": round(max(triggered_quanta), 4) if triggered_quanta else None,
        "plateau_ratio": round(max(plateaus), 4) if plateaus else None,
        "estimated_effective_bits": round(min(bits_list), 2) if bits_list else None,
        "axes": axes_summary,
    }


def evaluate_unjitter_stability(
    pairs: list[MotionPair],
    motion_resolution: dict[str, Any],
    authenticity: dict[str, Any] | None,
    jitter_resolution: dict[str, Any],
    declared_cancellation: bool,
) -> dict[str, Any]:
    if not pairs or authenticity is None:
        return {"status": "inconclusive", "reason": "No usable frame pairs for unjitter stability analysis."}

    has_nonzero_jitter = any(
        pair.previous_jitter != (0.0, 0.0) or pair.current_jitter != (0.0, 0.0)
        for pair in pairs
    )
    if not has_nonzero_jitter:
        return {
            "status": "unjittered_static" if authenticity.get("observed_pixel_state") == "unjittered" else "inconclusive",
            "documented_median_step_pixels": authenticity.get("median_step_pixels"),
            "best_scale": [1.0, 1.0],
            "best_median_step_pixels": authenticity.get("median_step_pixels"),
            "reason": "Metadata jitter offsets are identically zero.",
        }

    assumed_axes = authenticity.get("assumed_motion_scale_axes") or []
    compensation_ok = bool(assumed_axes) or motion_compensation_supported(pairs, motion_resolution)
    if not compensation_ok:
        return {
            "status": "inconclusive",
            "reason": "Active motion axes are unresolved; static-edge residual shake cannot be isolated.",
        }

    motion_multiplier = authenticity.get("motion_scale_multiplier") or list(motion_resolution["value"])
    candidate_scales: list[tuple[float, float]] = list(SIGN_PAIRS)
    extra_pairs = [jitter_resolution.get("value"), *(jitter_resolution.get("candidates") or [])]
    for raw_pair in extra_pairs:
        if isinstance(raw_pair, (list, tuple)) and len(raw_pair) == 2:
            cand_pair = (float(raw_pair[0]), float(raw_pair[1]))
            if cand_pair not in candidate_scales:
                candidate_scales.append(cand_pair)

    def _measure_scale(scale_xy: tuple[float, float] | None) -> tuple[float | None, float | None, int]:
        shifts: list[tuple[float, float]] = []
        for pair in pairs[:10]:
            prev_img = pair.jitter_previous if pair.jitter_previous is not None else pair.previous
            curr_img = pair.jitter_current if pair.jitter_current is not None else pair.current
            if scale_xy is not None:
                prev_img = unjitter_signal(prev_img, pair.previous_jitter, scale_xy)
                curr_img = unjitter_signal(curr_img, pair.current_jitter, scale_xy)
            scaled_mv = pair.motion * np.asarray(pair.base_scale) * motion_multiplier
            if declared_cancellation:
                j_scale = scale_xy if scale_xy is not None else (1.0, 1.0)
                delta = (np.asarray(pair.current_jitter) - pair.previous_jitter) * np.asarray(j_scale)
                scaled_mv = scaled_mv - delta
            shift = estimate_pair_subpixel_shift(prev_img, curr_img, scaled_mv)
            if shift is not None:
                shifts.append(shift)
        if len(shifts) < 3:
            return None, None, len(shifts)
        mags = [math.hypot(dx, dy) for dx, dy in shifts]
        med = float(np.median(mags))
        flips = sum(
            1
            for (dx0, dy0), (dx1, dy1) in zip(shifts, shifts[1:])
            if (dx0 * dx1 < -1e-6) or (dy0 * dy1 < -1e-6)
        )
        return med, float(flips / (len(shifts) - 1)), len(shifts)

    raw_med, raw_flip, raw_n = _measure_scale(None)
    if raw_med is None or raw_n < 3:
        return {"status": "inconclusive", "reason": "Insufficient static high-gradient edge pairs."}

    per_candidate: list[dict[str, Any]] = []
    for cand in candidate_scales:
        med, flip, n_pairs = _measure_scale(cand)
        if med is not None:
            per_candidate.append({
                "jitter_scale": [float(cand[0]), float(cand[1])],
                "median_step_pixels": round(med, 4),
                "sign_flip_rate": round(flip or 0.0, 4),
                "sampled_pairs": n_pairs,
            })
    if not per_candidate:
        return {"status": "inconclusive", "reason": "Could not evaluate unjittered frame pairs."}

    doc_entry = next((c for c in per_candidate if c["jitter_scale"] == [1.0, 1.0]), per_candidate[0])
    best_entry = min(per_candidate, key=lambda c: c["median_step_pixels"])
    doc_med = float(doc_entry["median_step_pixels"])
    best_med = float(best_entry["median_step_pixels"])
    best_flip = float(best_entry["sign_flip_rate"])
    conv_ratio = best_med / max(raw_med, 1e-6)

    if doc_med <= 0.08 and (raw_med < 0.08 or doc_med <= 0.70 * raw_med):
        status = "stable_documented"
    elif best_med <= 0.08 and best_med <= 0.65 * max(raw_med, 0.08):
        status = "stabilized_with_override"
    elif (
        authenticity.get("observed_pixel_state") != "unjittered"
        and raw_med >= 0.08
        and best_med > 0.11
        and conv_ratio > 0.65
        and best_flip >= 0.45
    ):
        status = "residual_shake"
    else:
        status = "inconclusive"

    return {
        "status": status,
        "raw_median_step_pixels": round(raw_med, 4),
        "raw_sign_flip_rate": round(raw_flip or 0.0, 4),
        "documented_median_step_pixels": round(doc_med, 4),
        "best_scale": best_entry["jitter_scale"],
        "best_median_step_pixels": round(best_med, 4),
        "best_sign_flip_rate": round(best_flip, 4),
        "convergence_ratio": round(conv_ratio, 4),
        "candidates": per_candidate,
    }
