# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np
import OpenEXR


MAX_IMAGE_PIXELS = 64 * 1024 * 1024


class ExrReadError(RuntimeError):
    pass


@dataclass(frozen=True)
class ExrInfo:
    width: int
    height: int
    channels: tuple[str, ...]
    pixel_types: dict[str, str]
    statistics: dict[str, dict[str, Any]]


def _point_coordinates(point: Any) -> tuple[int, int]:
    if hasattr(point, "x") and hasattr(point, "y"):
        return int(point.x), int(point.y)
    values = np.asarray(point, dtype=np.int64).reshape(-1)
    if values.size != 2:
        raise ValueError("OpenEXR data-window point must contain two coordinates")
    return int(values[0]), int(values[1])


def exr_dimensions(image: Any) -> tuple[int, int]:
    try:
        data_window = image.header()["dataWindow"]
        if hasattr(data_window, "min") and hasattr(data_window, "max"):
            minimum = data_window.min
            maximum = data_window.max
        else:
            minimum, maximum = data_window
        min_x, min_y = _point_coordinates(minimum)
        max_x, max_y = _point_coordinates(maximum)
    except (AttributeError, KeyError, TypeError, ValueError) as error:
        raise ExrReadError(f"OpenEXR image has an invalid data window: {error}") from error

    width = max_x - min_x + 1
    height = max_y - min_y + 1
    if width <= 0 or height <= 0:
        raise ExrReadError(f"OpenEXR image has invalid dimensions: {width}x{height}")
    return width, height


def read_exr(path: Path, *, max_pixels: int | None = None) -> ExrInfo:
    if max_pixels is not None and max_pixels <= 0:
        raise ValueError("max_pixels must be positive when provided")

    try:
        if max_pixels is not None:
            _check_image_limit(path, max_pixels)
        with OpenEXR.File(str(path), separate_channels=True) as image:
            width, height = exr_dimensions(image)
            if max_pixels is not None and width > max_pixels // height:
                raise ExrReadError(
                    f"OpenEXR dimensions are unsupported for diagnostics: {width}x{height}"
                )

            channels = image.channels()
            if not channels:
                raise ExrReadError("OpenEXR image contains no channels")

            shapes = {name: tuple(np.asarray(channel.pixels).shape) for name, channel in channels.items()}
            invalid_shapes = {name: shape for name, shape in shapes.items() if len(shape) != 2}
            if invalid_shapes:
                raise ExrReadError(f"OpenEXR channels are not two-dimensional: {invalid_shapes}")
            if len(set(shapes.values())) != 1:
                raise ExrReadError(f"OpenEXR channels have inconsistent dimensions: {shapes}")

            actual_height, actual_width = next(iter(shapes.values()))
            if (actual_width, actual_height) != (width, height):
                raise ExrReadError(
                    "OpenEXR channel dimensions do not match the image data window: "
                    f"{actual_width}x{actual_height} versus {width}x{height}"
                )
            statistics: dict[str, dict[str, Any]] = {}
            pixel_types: dict[str, str] = {}
            for name in sorted(channels):
                channel = channels[name]
                pixels = np.asarray(channel.pixels)
                finite = np.isfinite(pixels) if np.issubdtype(pixels.dtype, np.floating) else np.ones(
                    pixels.shape, dtype=bool
                )
                finite_values = pixels[finite]
                statistics[name] = {
                    "nan": int(np.isnan(pixels).sum()) if np.issubdtype(pixels.dtype, np.floating) else 0,
                    "posinf": int(np.isposinf(pixels).sum()) if np.issubdtype(pixels.dtype, np.floating) else 0,
                    "neginf": int(np.isneginf(pixels).sum()) if np.issubdtype(pixels.dtype, np.floating) else 0,
                    "min": float(finite_values.min()) if finite_values.size else None,
                    "max": float(finite_values.max()) if finite_values.size else None,
                }
                pixel_types[name] = str(channel.type())

            return ExrInfo(
                width=int(width),
                height=int(height),
                channels=tuple(sorted(channels)),
                pixel_types=pixel_types,
                statistics=statistics,
            )
    except ExrReadError:
        raise
    except (OSError, RuntimeError, ValueError) as error:
        raise ExrReadError(str(error)) from error


def _check_image_limit(path: Path, max_pixels: int, *, strict_rgb: bool = False) -> None:
    with OpenEXR.File(str(path), header_only=True) as image:
        if strict_rgb:
            if len(image.parts) != 1 or image.header().get("type") not in (OpenEXR.scanlineimage, OpenEXR.tiledimage):
                raise ExrReadError("HDR comparison requires a single-part, non-deep EXR")
            channels = image.header()["channels"]
            names = {channel.name for channel in channels}
            if not {"R", "G", "B"} <= names or not names <= {"R", "G", "B", "A"}:
                raise ExrReadError("HDR comparison requires unlayered RGB with optional A only")
            if any(channel.xSampling != 1 or channel.ySampling != 1 for channel in channels):
                raise ExrReadError("HDR comparison requires full-resolution channels")
        width, height = exr_dimensions(image)
        if width > max_pixels // height:
            raise ExrReadError(f"OpenEXR dimensions exceed the pixel limit: {width}x{height}")


def read_exr_rgb(
    path: Path, *, max_pixels: int | None = None, require_floating: bool = False
) -> np.ndarray:
    limit = MAX_IMAGE_PIXELS if max_pixels is None else max_pixels
    if limit <= 0:
        raise ValueError("max_pixels must be positive")
    try:
        _check_image_limit(path, limit, strict_rgb=require_floating)
        with OpenEXR.File(str(path), separate_channels=True) as image:
            width, height = exr_dimensions(image)
            channels = image.channels()
            if not {"R", "G", "B"} <= channels.keys():
                raise ExrReadError("Colour comparison requires R, G and B channels")
            source_arrays = [np.asarray(channels[name].pixels) for name in ("R", "G", "B")]
            if require_floating and any(array.dtype not in (np.dtype("float16"), np.dtype("float32")) for array in source_arrays):
                raise ExrReadError("HDR colour comparison requires HALF or FLOAT RGB channels")
            arrays = [np.asarray(array, dtype=np.float32) for array in source_arrays]
            if any(array.shape != (height, width) for array in arrays):
                raise ExrReadError("Colour channel shapes do not match the data window")
            if not all(np.all(np.isfinite(array)) for array in arrays):
                raise ExrReadError("Colour comparison contains non-finite pixels")
            return np.stack(arrays, axis=-1)
    except ExrReadError:
        raise
    except (OSError, RuntimeError, ValueError) as error:
        raise ExrReadError(str(error)) from error
