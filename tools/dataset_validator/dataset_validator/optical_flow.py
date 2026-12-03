# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

import math
from typing import Any

import numpy as np

from .resolution import sample_points_bilinear


OF_INPUT_MAX_HEIGHT = 1080
COMPARISON_ROWS_PER_TILE = 64


def optical_flow_pixel_scale(
    units: str, flow_shape: tuple[int, int], target_size: tuple[int, int],
) -> tuple[float, float]:
    height, width = flow_shape
    if min(height, width, *target_size) <= 0:
        raise ValueError("OF and target dimensions must be positive")
    if units == "uv":
        return float(width), float(height)
    if units != "of_input_pixels":
        raise ValueError(f"Unsupported optical-flow units: {units!r}")
    target_width, target_height = target_size
    input_height = min(target_height, OF_INPUT_MAX_HEIGHT)
    input_width = round(target_width * input_height / target_height)
    if input_width <= 0:
        raise ValueError("Target aspect ratio produces a zero-width OF input")
    return width / input_width, height / input_height


def compare_optical_flow_pairs(
    tp1: np.ndarray, tm1: np.ndarray, tm3: np.ndarray,
    flow_pixels: np.ndarray, *, direction: str,
) -> dict[str, Any]:
    if (
        tp1.ndim != 3 or tp1.shape[-1] != 3
        or tm1.shape != tp1.shape or tm3.shape != tp1.shape
        or flow_pixels.shape != (*tp1.shape[:2], 2)
    ):
        raise ValueError("OF comparison requires matching RGB images and an XY flow field")
    if direction not in ("forward", "backward"):
        raise ValueError(f"Unsupported optical-flow direction: {direction!r}")
    if not all(np.all(np.isfinite(array)) for array in (tp1, tm1, tm3, flow_pixels)):
        raise ValueError("OF comparison requires finite colour and flow values")

    height, width = tp1.shape[:2]
    squared_errors = np.zeros(2, dtype=np.float64)
    valid_pixels = 0
    for start in range(0, height, COMPARISON_ROWS_PER_TILE):
        stop = min(height, start + COMPARISON_ROWS_PER_TILE)
        y, x = np.meshgrid(np.arange(start, stop), np.arange(width), indexing="ij")
        motion = flow_pixels[start:stop].astype(np.float64)
        sx, sy = x + motion[..., 0], y + motion[..., 1]
        valid = (sx >= 0) & (sx <= width - 1) & (sy >= 0) & (sy <= height - 1)
        if not np.any(valid):
            continue
        x, y, sx, sy = x[valid], y[valid], sx[valid], sy[valid]
        for index, reference in enumerate((tm1, tm3)):
            sampled_image = tp1 if direction == "forward" else reference
            sampled = np.stack([
                sample_points_bilinear(sampled_image[..., channel], sx, sy)
                for channel in range(3)
            ], axis=-1)
            expected = reference[y, x] if direction == "forward" else tp1[y, x]
            squared_errors[index] += np.square(
                sampled.astype(np.float64) - expected.astype(np.float64)
            ).sum(dtype=np.float64)
        valid_pixels += len(x)
    if valid_pixels == 0:
        return {"status": "not_compared", "reason": "No common in-bounds warp pixels"}
    mse = squared_errors / (valid_pixels * 3)
    psnr = [math.inf if error == 0.0 else -10.0 * math.log10(error) for error in mse]
    return {
        "status": "warning" if mse[1] < mse[0] else "no_warning",
        "valid_pixels": valid_pixels,
        "psnr_peak": 1.0,
        "mse_tm1": float(mse[0]),
        "mse_tm3": float(mse[1]),
        "psnr_tm1": psnr[0],
        "psnr_tm3": psnr[1],
    }
