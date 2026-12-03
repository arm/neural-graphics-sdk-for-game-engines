# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

from collections import OrderedDict
from dataclasses import dataclass
import json
import math
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
from typing import Any, Sequence
import zlib

import numpy as np

from .exr_reader import ExrReadError, MAX_IMAGE_PIXELS, read_exr_rgb
from .model import Finding, REPLAYABLE_ERROR_CHECK_IDS, ValidationReport
from .profiles import ProfileError, load_profile
from .validator import ValidationError


DIAGNOSTIC_SCHEMA_VERSION = 4
SUPPORTED_DIAGNOSTIC_PROFILES = ("nss-replay-v1",)
SUPPORTED_DIAGNOSTICS = ("jitter", "histogram")
DIAGNOSTIC_CHOICES = ("none", "auto", "all", "jitter", "histogram")
AUTO_FRAME_LIMIT = 8
MAX_JITTER_VIDEO_FRAMES = 64
JITTER_VIDEO_FPS = 15
MAX_SELECTED_FRAMES = 256
HISTOGRAM_BINS = 64
FRAME_CACHE_LIMIT = 2
PREVIEW_WIDTH = 640
PREVIEW_HEIGHT = 360
PANEL_SEPARATOR_WIDTH = 4
PANEL_SEPARATOR_LUMA = 32
DARK_LUMA_THRESHOLD = 0.1
BRIGHT_LUMA_THRESHOLD = 0.9
SRGB_LINEAR_CUTOFF = 0.0031308
SRGB_LINEAR_SLOPE = 12.92
SRGB_GAMMA = 2.4
SRGB_ALPHA = 1.055
SRGB_OFFSET = 0.055
BT709_WEIGHTS = (0.2126, 0.7152, 0.0722)
FLOAT32_MAX = float(np.finfo(np.float32).max)
MAX_FP16 = 65504.0
SEQUENCE_PATTERN = re.compile(r"[0-9]+")
SCALE_PATTERN = re.compile(r"x[0-9]+(?:_[0-9]+)?")

ALIGNMENT_ONLY_ERROR_CHECK_IDS = frozenset({
    "metadata.samples.count.mismatch",
    "metadata.frame_index.range",
    "jitter.sample_count.mismatch",
})


class DiagnosticError(ValidationError):
    pass


@dataclass(frozen=True)
class _FrameState:
    frame: int
    exposure: float
    exposure_source: str
    jitter_source: str
    jitter_pixels: tuple[float, float]
    raw_color: np.ndarray
    processed_color: np.ndarray
    unjittered_color: np.ndarray


def _parse_positive_float(value: Any, description: str) -> float:
    if not isinstance(value, (int, float)) or isinstance(value, bool):
        raise DiagnosticError(f"{description}: {value!r}")
    try:
        parsed = float(value)
    except (OverflowError, ValueError) as error:
        raise DiagnosticError(f"{description}: {value!r}") from error
    if not math.isfinite(parsed) or parsed <= 0.0:
        raise DiagnosticError(f"{description}: {value!r}")
    return parsed


def _resolve_input_path(
    root: Path,
    path: Path,
    description: str,
    *,
    directory: bool = False,
    require_file: bool = True,
) -> Path:
    try:
        resolved = path.resolve(strict=True)
    except (OSError, RuntimeError) as error:
        raise DiagnosticError(f"Cannot resolve {description} {path}: {error}") from error
    if resolved != root and root not in resolved.parents:
        raise DiagnosticError(f"{description.capitalize()} escapes the dataset root: {path}")
    if directory and not resolved.is_dir():
        raise DiagnosticError(f"{description.capitalize()} is not a directory: {resolved}")
    if not directory and require_file and not resolved.is_file():
        raise DiagnosticError(f"{description.capitalize()} is not a file: {resolved}")
    return resolved


def read_dataset_exposure_override(dataset_path: str | Path) -> float | None:
    try:
        dataset_root = Path(dataset_path).expanduser().resolve()
    except (OSError, RuntimeError) as error:
        raise DiagnosticError(f"Cannot resolve dataset path {dataset_path}: {error}") from error
    if not dataset_root.is_dir():
        raise DiagnosticError(f"Dataset path is not a directory: {dataset_root}")
    candidate = dataset_root / "config.json"
    if not candidate.exists() and not candidate.is_symlink():
        return None
    config_path = _resolve_input_path(dataset_root, candidate, "dataset config")
    payload = _NssDataset._read_json(config_path, "dataset config")
    if "Exposure" not in payload:
        return None
    return _parse_positive_float(
        payload["Exposure"],
        "config.json Exposure must be a finite value greater than zero",
    )


def resolve_requested_diagnostics(
    raw_diagnostics: Sequence[str] | None,
    *,
    profile: str | None,
    post_replay: bool = False,
) -> tuple[str, ...]:
    if not raw_diagnostics:
        return ()
    requested = set(raw_diagnostics)
    unsupported = sorted(requested - set(DIAGNOSTIC_CHOICES))
    if unsupported:
        raise DiagnosticError(f"Unsupported diagnostics: {unsupported}")
    if "none" in requested:
        if len(requested) > 1:
            raise DiagnosticError("--diagnostics none cannot be combined with other diagnostic options.")
        return ()
    if post_replay:
        raise DiagnosticError(
            "--diagnostics is only supported for pre-replay input validation, not post-replay output validation."
        )
    if profile not in SUPPORTED_DIAGNOSTIC_PROFILES:
        if requested == {"auto"}:
            return ()
        raise DiagnosticError(
            f"--diagnostics is only supported for NSS profiles ({', '.join(SUPPORTED_DIAGNOSTIC_PROFILES)}), "
            f"got {profile!r}."
        )
    if "all" in requested or requested == {"auto"}:
        return SUPPORTED_DIAGNOSTICS
    return tuple(name for name in SUPPORTED_DIAGNOSTICS if name in requested)


class _NssDataset:
    def __init__(
        self,
        root: Path,
        sequence: str,
        scale: str,
        profile: dict[str, Any],
        exposure_override: float | None,
    ):
        self.root = root
        self.sequence = sequence
        self.scale = scale
        self.profile = profile
        self.jitter_keys = tuple(profile["jitter"]["keys"])
        self.exposure_field = str(profile["exposure"]["field"])
        self.metadata_path = _resolve_input_path(
            root,
            root / f"{sequence}.json",
            "sequence metadata",
        )
        self.metadata = self._read_json(self.metadata_path, "sequence metadata")
        self.frames = self._index_frames()
        self.ratio_index = self._ratio_index()
        self.color_directory = self._resolve_lane_directory(
            profile["lanes"]["color"]["paths"],
            "color",
        )
        self.color_files = self._index_exr_files(self.color_directory)
        self.exposure_override = exposure_override
        self._frame_cache: OrderedDict[int, _FrameState] = OrderedDict()

    @staticmethod
    def _read_json(path: Path, description: str) -> dict[str, Any]:
        try:
            payload = json.loads(path.read_text(encoding="utf-8"))
        except FileNotFoundError as error:
            raise DiagnosticError(f"Missing {description}: {path}") from error
        except UnicodeDecodeError as error:
            raise DiagnosticError(
                f"{description.capitalize()} is not valid UTF-8: {path}: byte {error.start}"
            ) from error
        except OSError as error:
            raise DiagnosticError(f"Cannot read {description} {path}: {error}") from error
        except json.JSONDecodeError as error:
            raise DiagnosticError(f"Invalid JSON in {description} {path}: {error}") from error
        if not isinstance(payload, dict):
            raise DiagnosticError(f"{description.capitalize()} must contain a JSON object: {path}")
        return payload

    def _index_frames(self) -> dict[int, dict[str, Any]]:
        frames = self.metadata.get("Frames")
        if not isinstance(frames, list):
            raise DiagnosticError(f"Frames array is missing from {self.metadata_path}")
        indexed: dict[int, dict[str, Any]] = {}
        for entry in frames:
            if not isinstance(entry, dict):
                continue
            frame = entry.get("Frame", entry.get("FrameNumber"))
            if isinstance(frame, int) and not isinstance(frame, bool) and frame >= 0:
                indexed[frame] = entry
        if not indexed:
            raise DiagnosticError(f"No indexed frames were found in {self.metadata_path}")
        return indexed

    def _ratio_index(self) -> int:
        indices = self.metadata.get("UpscalingRatiosIndices")
        ratio_key = f"{self.scale.replace('.', '_')}_index"
        if not isinstance(indices, dict) or not isinstance(indices.get(ratio_key), int) or isinstance(indices.get(ratio_key), bool):
            raise DiagnosticError(f"Missing UpscalingRatiosIndices.{ratio_key} in {self.metadata_path}")
        ratio_index = indices[ratio_key]
        if ratio_index < 0:
            raise DiagnosticError(f"UpscalingRatiosIndices.{ratio_key} must be non-negative")
        return ratio_index

    def _resolve_lane_directory(
        self,
        templates: Sequence[str],
        kind: str,
    ) -> Path:
        candidates = [
            self.root / template.format(scale=self.scale, sequence=self.sequence)
            for template in templates
        ]
        invalid_candidates: list[DiagnosticError] = []
        for candidate in candidates:
            if candidate.exists() or candidate.is_symlink():
                try:
                    return _resolve_input_path(
                        self.root,
                        candidate,
                        f"{kind} directory",
                        directory=True,
                    )
                except DiagnosticError as error:
                    invalid_candidates.append(error)
        if invalid_candidates:
            raise invalid_candidates[0]
        expected = ", ".join(str(candidate) for candidate in candidates)
        raise DiagnosticError(f"Missing {kind} directory; expected one of: {expected}")

    def _index_exr_files(self, directory: Path) -> dict[int, Path]:
        indexed: dict[int, Path] = {}
        for path in directory.iterdir():
            if path.suffix.lower() != ".exr" or not path.stem.isdigit():
                continue
            resolved = _resolve_input_path(
                self.root,
                path,
                "OpenEXR input",
                require_file=False,
            )
            if resolved.is_file():
                indexed[int(path.stem)] = resolved
        return indexed

    @property
    def available_frames(self) -> list[int]:
        return sorted(self.frames)

    def frame_has_usable_metadata(self, frame: int) -> bool:
        metadata = self.frames.get(frame)
        if metadata is None:
            return False
        if self.exposure_override is None:
            raw_exp = metadata.get(self.exposure_field)
            if (
                not isinstance(raw_exp, (int, float))
                or isinstance(raw_exp, bool)
                or not math.isfinite(float(raw_exp))
                or float(raw_exp) <= 0.0
            ):
                return False
        if "MotionVectorScale" in metadata:
            mvs = metadata["MotionVectorScale"]
            if (
                not isinstance(mvs, list)
                or len(mvs) != 2
                or any(
                    not isinstance(v, (int, float))
                    or isinstance(v, bool)
                    or not math.isfinite(float(v))
                    or abs(float(v)) > FLOAT32_MAX
                    for v in mvs
                )
            ):
                return False
        for key in self.jitter_keys:
            values = metadata.get(key)
            if not isinstance(values, list) or self.ratio_index >= len(values):
                continue
            entry = values[self.ratio_index]
            if not isinstance(entry, dict):
                continue
            jx, jy = entry.get("X"), entry.get("Y")
            if all(
                isinstance(c, (int, float)) and not isinstance(c, bool) and math.isfinite(float(c))
                for c in (jx, jy)
            ):
                return True
        return False

    def frame_state(self, frame: int) -> _FrameState:
        if frame in self._frame_cache:
            self._frame_cache.move_to_end(frame)
            return self._frame_cache[frame]
        metadata = self.frames.get(frame)
        if metadata is None:
            raise DiagnosticError(f"Frame {frame} is not present in sequence {self.sequence}")

        color_path = self.color_files.get(frame)
        if color_path is None:
            raise DiagnosticError(f"Color input is missing for frame {frame}")
        try:
            raw_color = read_exr_rgb(color_path, max_pixels=MAX_IMAGE_PIXELS)
        except ExrReadError as error:
            raise DiagnosticError(f"Cannot read OpenEXR file {color_path}: {error}") from error
        height, width, _ = raw_color.shape
        exposure = self.exposure_override
        if exposure is None:
            exposure_source = "sequence metadata"
            exposure_value = metadata.get(self.exposure_field)
            exposure = _parse_positive_float(
                exposure_value,
                f"Frame {frame} has an invalid Exposure value",
            )
        else:
            exposure_source = "config.json"

        jitter_source, jitter_pixels = self._jitter_pixels(metadata, width, height)
        processed_color = _karis_tonemap(raw_color, exposure)
        unjittered_raw_color = _shift_image(
            raw_color,
            source_offset_x=-jitter_pixels[0],
            source_offset_y=-jitter_pixels[1],
        )
        unjittered_color = _karis_tonemap(unjittered_raw_color, exposure)
        state = _FrameState(
            frame=frame,
            exposure=exposure,
            exposure_source=exposure_source,
            jitter_source=jitter_source,
            jitter_pixels=jitter_pixels,
            raw_color=raw_color,
            processed_color=processed_color,
            unjittered_color=unjittered_color,
        )
        self._frame_cache[frame] = state
        self._frame_cache.move_to_end(frame)
        if len(self._frame_cache) > FRAME_CACHE_LIMIT:
            self._frame_cache.popitem(last=False)
        return state

    def _jitter_pixels(
        self,
        metadata: dict[str, Any],
        width: int,
        height: int,
    ) -> tuple[str, tuple[float, float]]:
        for key in self.jitter_keys:
            values = metadata.get(key)
            if not isinstance(values, list) or self.ratio_index >= len(values):
                continue
            value = values[self.ratio_index]
            if not isinstance(value, dict):
                continue
            x = value.get("X")
            y = value.get("Y")
            if all(
                isinstance(component, (int, float))
                and not isinstance(component, bool)
                and math.isfinite(float(component))
                for component in (x, y)
            ):
                return key, (float(x) * width, float(y) * height)
        raise DiagnosticError(
            f"Frame {metadata.get('Frame', metadata.get('FrameNumber'))} "
            f"has no finite jitter entry for scale {self.scale}"
        )


def _karis_tonemap(color: np.ndarray, exposure: float) -> np.ndarray:
    with np.errstate(over="ignore", invalid="ignore"):
        half_color = color.astype(np.float16, copy=False)
        half_exposure = np.asarray(
            min(max(float(exposure), 0.0), MAX_FP16),
            dtype=np.float16,
        )
        scaled = half_color * half_exposure
    safe = np.nan_to_num(
        scaled,
        nan=0.0,
        posinf=MAX_FP16,
        neginf=0.0,
    )
    safe = np.clip(safe, 0.0, MAX_FP16).astype(np.float16, copy=False)
    maximum = np.max(safe.astype(np.float32), axis=2, keepdims=True)
    return (
        (safe.astype(np.float32) / (1.0 + maximum))
        .astype(np.float16)
        .astype(np.float32)
    )


def _sample_bilinear(image: np.ndarray, source_x: np.ndarray, source_y: np.ndarray) -> np.ndarray:
    height, width, _ = image.shape
    clipped_x = np.clip(source_x, 0.0, float(width - 1))
    clipped_y = np.clip(source_y, 0.0, float(height - 1))
    x0 = np.floor(clipped_x).astype(np.int64)
    y0 = np.floor(clipped_y).astype(np.int64)
    x1 = np.minimum(x0 + 1, width - 1)
    y1 = np.minimum(y0 + 1, height - 1)
    weight_x = (clipped_x - x0)[..., None]
    weight_y = (clipped_y - y0)[..., None]

    top = image[y0, x0] * (1.0 - weight_x) + image[y0, x1] * weight_x
    bottom = image[y1, x0] * (1.0 - weight_x) + image[y1, x1] * weight_x
    return top * (1.0 - weight_y) + bottom * weight_y


def _shift_image(image: np.ndarray, source_offset_x: float, source_offset_y: float) -> np.ndarray:
    height, width, _ = image.shape
    grid_y, grid_x = np.mgrid[0:height, 0:width].astype(np.float32)
    return _sample_bilinear(
        image,
        grid_x + np.float32(source_offset_x),
        grid_y + np.float32(source_offset_y),
    )


def _to_display_rgb(color: np.ndarray) -> np.ndarray:
    linear = np.clip(color, 0.0, 1.0)
    srgb = np.where(
        linear <= SRGB_LINEAR_CUTOFF,
        linear * SRGB_LINEAR_SLOPE,
        SRGB_ALPHA * np.power(linear, 1.0 / SRGB_GAMMA) - SRGB_OFFSET,
    )
    return np.rint(np.clip(srgb, 0.0, 1.0) * 255.0).astype(np.uint8)


def _preview_image(array: np.ndarray) -> np.ndarray:
    height, width, _ = array.shape
    scale = min(PREVIEW_WIDTH / width, PREVIEW_HEIGHT / height)
    resized_width = max(1, int(round(width * scale)))
    resized_height = max(1, int(round(height * scale)))
    source_x = np.linspace(0.0, width - 1, resized_width, dtype=np.float32)
    source_y = np.linspace(0.0, height - 1, resized_height, dtype=np.float32)
    grid_x, grid_y = np.meshgrid(source_x, source_y)
    resized = _sample_bilinear(array.astype(np.float32) / 255.0, grid_x, grid_y)
    resized_u8 = np.rint(np.clip(resized, 0.0, 1.0) * 255.0).astype(np.uint8)
    preview = np.zeros((PREVIEW_HEIGHT, PREVIEW_WIDTH, 3), dtype=np.uint8)
    offset_x = (PREVIEW_WIDTH - resized_width) // 2
    offset_y = (PREVIEW_HEIGHT - resized_height) // 2
    preview[offset_y : offset_y + resized_height, offset_x : offset_x + resized_width] = resized_u8
    return preview


def _png_chunk(chunk_type: bytes, data: bytes) -> bytes:
    payload = chunk_type + data
    checksum = zlib.crc32(payload) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + payload + struct.pack(">I", checksum)


def _write_png(path: Path, image: np.ndarray) -> None:
    if image.dtype != np.uint8 or image.ndim != 3 or image.shape[2] != 3:
        raise DiagnosticError("PNG output must be an HxWx3 uint8 array.")
    height, width, _ = image.shape
    scanlines = b"".join(b"\x00" + image[row].tobytes() for row in range(height))
    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    payload = (
        b"\x89PNG\r\n\x1a\n"
        + _png_chunk(b"IHDR", header)
        + _png_chunk(b"IDAT", zlib.compress(scanlines, level=6))
        + _png_chunk(b"IEND", b"")
    )
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(payload)


def _histogram_metrics(state: _FrameState) -> tuple[np.ndarray, dict[str, Any]]:
    finite_pixels = np.all(np.isfinite(state.raw_color), axis=2)
    negative_pixels = finite_pixels & np.any(state.raw_color < 0.0, axis=2)
    luminance = np.dot(
        state.processed_color,
        np.asarray(BT709_WEIGHTS, dtype=np.float32),
    )
    histogram, _ = np.histogram(luminance, bins=HISTOGRAM_BINS, range=(0.0, 1.0))
    dark_pixels = int(np.count_nonzero(luminance < DARK_LUMA_THRESHOLD))
    bright_pixels = int(np.count_nonzero(luminance > BRIGHT_LUMA_THRESHOLD))
    percentiles = (
        np.percentile(luminance, (1.0, 50.0, 99.0)).tolist()
        if luminance.size
        else [None, None, None]
    )
    metrics = {
        "sample_count": int(luminance.size),
        "non_finite_pixels": int(finite_pixels.size - finite_pixels.sum()),
        "negative_input_pixels": int(negative_pixels.sum()),
        "dark_pixels": dark_pixels,
        "bright_pixels": bright_pixels,
        "dark_fraction": float(dark_pixels / luminance.size),
        "bright_fraction": float(bright_pixels / luminance.size),
        "tonemapped_out_of_range_pixels": int(
            np.count_nonzero((luminance < 0.0) | (luminance > 1.0))
        ),
        "luminance_percentiles": {
            "p01": percentiles[0],
            "p50": percentiles[1],
            "p99": percentiles[2],
        },
        "bins": histogram.astype(int).tolist(),
        "interpretation": (
            "Karis-tonemapped raw input approximation before model quantization; "
            "this is not a decoded runtime tensor."
        ),
    }
    return histogram, metrics


def _histogram_chart(histogram: np.ndarray) -> np.ndarray:
    chart = np.full((PREVIEW_HEIGHT, PREVIEW_WIDTH, 3), (18, 18, 22), dtype=np.uint8)
    left = 36
    top = 18
    right = PREVIEW_WIDTH - 18
    bottom = PREVIEW_HEIGHT - 18
    chart[top : bottom + 1, left] = (170, 170, 170)
    chart[bottom, left : right + 1] = (170, 170, 170)
    maximum = max(int(histogram.max()), 1)
    chart_height = bottom - top
    bin_width = (right - left) / HISTOGRAM_BINS
    for index, count in enumerate(histogram):
        x0 = int(round(left + index * bin_width))
        x1 = max(x0 + 1, int(round(left + (index + 1) * bin_width)))
        bar_height = int(round(chart_height * int(count) / maximum))
        if bar_height > 0:
            chart[bottom - bar_height : bottom, x0 : x1 + 1] = (52, 205, 220)
    return chart


def _save_histogram(
    state: _FrameState,
    histogram: np.ndarray,
    path: Path,
) -> None:
    preview = _preview_image(_to_display_rgb(state.processed_color))
    chart = _histogram_chart(histogram)
    separator = np.full(
        (PREVIEW_HEIGHT, PANEL_SEPARATOR_WIDTH, 3),
        PANEL_SEPARATOR_LUMA,
        dtype=np.uint8,
    )
    _write_png(path, np.concatenate((preview, separator, chart), axis=1))


def _frame_selector(selector: str, available: Sequence[int]) -> list[int]:
    if not available:
        raise DiagnosticError("The selected sequence contains no usable frames for diagnostics.")
    if selector == "all":
        if len(available) > MAX_SELECTED_FRAMES:
            raise DiagnosticError(
                f"At most {MAX_SELECTED_FRAMES} frames may be selected per run; "
                "use separate bounded selections for larger captures."
            )
        return list(available)
    if selector == "auto":
        if len(available) <= AUTO_FRAME_LIMIT:
            return list(available)
        indices = np.linspace(0, len(available) - 1, AUTO_FRAME_LIMIT)
        return sorted({available[int(round(index))] for index in indices})

    available_min = min(available)
    available_max = max(available)
    requested: set[int] = set()

    def parse_number(value: str, item: str) -> int:
        try:
            return int(value)
        except (OverflowError, ValueError) as error:
            raise DiagnosticError(
                f"Frame selector item is too large to parse: {item!r}"
            ) from error

    for part in selector.split(","):
        item = part.strip()
        if not item:
            raise DiagnosticError(f"Invalid empty item in --diagnostic-frames {selector!r}")
        if "-" in item:
            start_text, end_text = item.split("-", 1)
            if not start_text.isdigit() or not end_text.isdigit():
                raise DiagnosticError(f"Invalid frame range {item!r}")
            start = parse_number(start_text, item)
            end = parse_number(end_text, item)
            if end < start:
                raise DiagnosticError(f"Frame range must be ascending: {item!r}")
            range_size = end - start + 1
            if range_size > MAX_SELECTED_FRAMES:
                raise DiagnosticError(
                    f"At most {MAX_SELECTED_FRAMES} frames may be selected per run: {item!r}"
                )
            if start < available_min or end > available_max:
                raise DiagnosticError(
                    f"Requested frame range {item!r} is outside the available aligned timeline "
                    f"{available_min}-{available_max}"
                )
            requested.update(range(start, end + 1))
        elif item.isdigit():
            requested.add(parse_number(item, item))
        else:
            raise DiagnosticError(f"Invalid frame selector item {item!r}")
        if len(requested) > MAX_SELECTED_FRAMES:
            raise DiagnosticError(
                f"At most {MAX_SELECTED_FRAMES} frames may be selected per run."
            )

    missing = sorted(requested - set(available))
    if missing:
        raise DiagnosticError(f"Requested diagnostic frames are absent or misaligned: {missing}")
    if not requested:
        raise DiagnosticError("No diagnostic frames were selected.")
    return sorted(requested)


def _validate_diagnostics_output_dir(dataset_root: Path, diagnostics_dir: Path) -> Path:
    try:
        resolved = diagnostics_dir.expanduser().resolve()
    except (OSError, RuntimeError) as error:
        raise DiagnosticError(f"Cannot resolve diagnostics output directory {diagnostics_dir}: {error}") from error
    if resolved == dataset_root or dataset_root in resolved.parents:
        raise DiagnosticError("Diagnostics output directory must be outside the dataset root.")
    if resolved.exists() or resolved.is_symlink():
        raise DiagnosticError(
            f"Diagnostics output directory already exists; choose a fresh workspace or path: {resolved}"
        )
    return resolved


def _histogram_interpretation(aggregate: dict[str, Any]) -> dict[str, Any]:
    histogram = aggregate.get("histogram", {})
    non_finite_pixels = int(histogram.get("non_finite_pixels", 0))
    negative_input_pixels = int(histogram.get("negative_input_pixels", 0))
    if non_finite_pixels or negative_input_pixels:
        assessment = "input_value_anomalies_detected"
        meaning = (
            "The sampled color input contains non-finite or negative values. Review the "
            "affected input before drawing exposure conclusions from the histogram."
        )
    else:
        assessment = "sampled_input_values_finite_and_non_negative"
        meaning = (
            "The sampled raw color values are finite and non-negative. The dark and bright "
            "fractions describe scene content after the public tonemapping approximation."
        )
    return {
        "assessment": assessment,
        "meaning": meaning,
        "does_not_mean": (
            "A concentration of dark or bright pixels proves underexposure, overexposure, "
            "lost detail, or correct final NSS output."
        ),
        "evidence": {
            "sample_count": histogram.get("sample_count"),
            "non_finite_pixels": non_finite_pixels,
            "negative_input_pixels": negative_input_pixels,
            "dark_fraction": histogram.get("dark_fraction"),
            "bright_fraction": histogram.get("bright_fraction"),
        },
        "inspect_next": [
            "Inspect the tonemapped image beside the histogram for visible tonal detail.",
            "Compare suspect frames with nearby frames and their exposure metadata.",
            "Use runtime-specific tooling if exact quantized tensor values are required.",
        ],
    }


def _is_alignment_or_replayable_error(finding: Finding) -> bool:
    if finding.check_id in REPLAYABLE_ERROR_CHECK_IDS:
        return True
    if finding.check_id in ALIGNMENT_ONLY_ERROR_CHECK_IDS:
        return True
    if finding.check_id.endswith(".frame_alignment"):
        return True
    if finding.check_id.endswith(".orphan_sequence"):
        return True
    return False


def _select_contiguous_aligned_window(
    aligned_frames: Sequence[int],
    limit: int = AUTO_FRAME_LIMIT,
    *,
    require_contiguous: bool = False,
) -> list[int]:
    if not aligned_frames:
        return []
    runs: list[list[int]] = []
    for frame in aligned_frames:
        if not runs or frame != runs[-1][-1] + 1:
            runs.append([frame])
        else:
            runs[-1].append(frame)
    multi_frame_runs = [run for run in runs if len(run) >= 2]
    if multi_frame_runs:
        return multi_frame_runs[0][:limit]
    if require_contiguous:
        return []
    return list(aligned_frames[:limit])


def _pad_even_dimensions(frame: np.ndarray) -> np.ndarray:
    height, width, _ = frame.shape
    pad_h = height % 2
    pad_w = width % 2
    if pad_h == 0 and pad_w == 0:
        return np.ascontiguousarray(frame, dtype=np.uint8)
    return np.ascontiguousarray(
        np.pad(frame, ((0, pad_h), (0, pad_w), (0, 0)), mode="edge"),
        dtype=np.uint8,
    )


def _start_ffmpeg_raw_pipe(
    ffmpeg_bin: str,
    output_path: Path,
    width: int,
    height: int,
    fps: int,
    codec_args: Sequence[str],
) -> subprocess.Popen[bytes]:
    output_path.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        ffmpeg_bin,
        "-loglevel",
        "error",
        "-y",
        "-f",
        "rawvideo",
        "-vcodec",
        "rawvideo",
        "-s",
        f"{width}x{height}",
        "-pix_fmt",
        "rgb24",
        "-r",
        str(fps),
        "-i",
        "-",
        *codec_args,
        "-movflags",
        "+faststart",
        str(output_path),
    ]
    return subprocess.Popen(
        cmd,
        stdin=subprocess.PIPE,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def _format_scale_slug(value: float) -> str:
    return f"{value:g}".replace("-", "m").replace("+", "").replace(".", "p")


def _classify_raw_jitter_input(
    seq_entry: dict[str, Any],
    *,
    has_nonzero_jitter: bool,
) -> dict[str, str]:
    jv = seq_entry.get("jitter_verification")
    declared = jv.get("declared_state") if isinstance(jv, dict) else None
    observed = jv.get("observed_pixel_state") if isinstance(jv, dict) else None

    if observed == "unjittered" and (has_nonzero_jitter or declared == "jittered"):
        return {
            "raw_state": "observed_unjittered_mismatch",
            "label": "Raw Input (Observed Unjittered, Non-Zero Metadata)",
            "badge_label": "Raw (Observed Unjittered)",
            "badge_tone": "fail",
            "phrase": "raw input observed unjittered despite non-zero metadata",
        }
    if observed == "jittered" and (not has_nonzero_jitter or declared == "unjittered"):
        return {
            "raw_state": "observed_jittered_mismatch",
            "label": "Raw Input (Observed Jittered, Declared Unjittered)",
            "badge_label": "Raw (Observed Jittered)",
            "badge_tone": "fail",
            "phrase": "raw input observed jittered despite unjittered declaration",
        }
    if not has_nonzero_jitter or declared == "unjittered":
        return {
            "raw_state": "unjittered",
            "label": "Raw Input (Unjittered)",
            "badge_label": "Raw (Unjittered)",
            "badge_tone": "neutral",
            "phrase": "raw unjittered input",
        }
    return {
        "raw_state": "jittered",
        "label": "Raw Input (Jittered)",
        "badge_label": "Raw (Jittered)",
        "badge_tone": "warn",
        "phrase": "raw jittered input",
    }


def _generate_jitter_videos(
    *,
    dataset: _NssDataset,
    sequence: str,
    aligned_frames: list[int],
    seq_entry: dict[str, Any],
    staging_root: Path,
    final_diagnostics_dir: Path,
    artifact_base_dir: Path | None,
) -> tuple[list[dict[str, Any]], list[str]]:
    video_frames = _select_contiguous_aligned_window(
        aligned_frames, limit=MAX_JITTER_VIDEO_FRAMES, require_contiguous=True
    )
    ffmpeg_bin = shutil.which("ffmpeg")
    if len(video_frames) < 2 or ffmpeg_bin is None:
        return [], []

    js_res = ((seq_entry.get("parameter_resolution") or {}).get("jitter_scale")) or {}
    variant_scales: list[tuple[float, float]] = []
    seen_scales: set[tuple[float, float]] = {(1.0, 1.0)}
    raw_candidates = list(js_res.get("candidates") or [])
    val_pair = js_res.get("value")
    if isinstance(val_pair, list) and len(val_pair) == 2:
        raw_candidates.insert(0, val_pair)
    for cand in raw_candidates:
        if isinstance(cand, (list, tuple)) and len(cand) == 2:
            pair = (float(cand[0]), float(cand[1]))
            if pair not in seen_scales:
                seen_scales.add(pair)
                variant_scales.append(pair)

    has_nonzero_jitter = any(
        any(abs(c) > 1e-6 for c in dataset._jitter_pixels(dataset.frames[frame], 1, 1)[1])
        for frame in video_frames
        if frame in dataset.frames
    )

    if not variant_scales and has_nonzero_jitter:
        for alt_pair in ((1.0, -1.0), (-1.0, 1.0), (-1.0, -1.0)):
            if alt_pair not in seen_scales:
                seen_scales.add(alt_pair)
                variant_scales.append(alt_pair)

    raw_meta = _classify_raw_jitter_input(
        seq_entry, has_nonzero_jitter=has_nonzero_jitter
    )
    doc_label = (
        "Unjittered (Documented JitterScale [1, 1])"
        if has_nonzero_jitter
        else "Documented JitterScale [1, 1] (Zero-Jitter No-Op)"
    )

    specs: list[tuple[str, str, str, tuple[float, float] | None]] = [
        ("raw_jittered", raw_meta["label"], "raw_jittered.mp4", None),
        (
            "documented_1_1",
            doc_label,
            "unjittered_documented.mp4",
            (1.0, 1.0),
        ),
    ]
    for sx, sy in variant_scales:
        sx_slug = _format_scale_slug(sx)
        sy_slug = _format_scale_slug(sy)
        specs.append(
            (
                f"variant_jit_{sx_slug}_{sy_slug}",
                f"Unjittered (Variant JitterScale [{sx:g}, {sy:g}])",
                f"unjittered_jit_{sx_slug}_{sy_slug}.mp4",
                (sx, sy),
            )
        )

    first_state = dataset.frame_state(video_frames[0])
    first_padded = _pad_even_dimensions(_to_display_rgb(first_state.processed_color))
    height, width, _ = first_padded.shape

    encoded_by_vid: dict[str, dict[str, Any]] = {}
    for codec_args in (
        ["-c:v", "libx264", "-g", "1", "-pix_fmt", "yuv420p", "-crf", "18", "-preset", "fast"],
        ["-c:v", "mpeg4", "-g", "1", "-pix_fmt", "yuv420p", "-q:v", "2"],
    ):
        procs: dict[str, tuple[subprocess.Popen[bytes], Path]] = {}
        try:
            for vid, _, filename, _ in specs:
                out_path = staging_root / sequence / "jitter" / filename
                procs[vid] = (
                    _start_ffmpeg_raw_pipe(ffmpeg_bin, out_path, width, height, JITTER_VIDEO_FPS, codec_args),
                    out_path,
                )
            for frame in video_frames:
                state = dataset.frame_state(frame)
                jx, jy = state.jitter_pixels
                for vid, _, _, scale_pair in specs:
                    proc, _ = procs[vid]
                    if proc.stdin is None:
                        continue
                    if scale_pair is None:
                        tonemapped = state.processed_color
                    elif scale_pair == (1.0, 1.0):
                        tonemapped = state.unjittered_color
                    else:
                        shifted = _shift_image(
                            state.raw_color,
                            source_offset_x=-jx * scale_pair[0],
                            source_offset_y=-jy * scale_pair[1],
                        )
                        tonemapped = _karis_tonemap(shifted, state.exposure)
                    padded = _pad_even_dimensions(_to_display_rgb(tonemapped))
                    try:
                        proc.stdin.write(padded.tobytes())
                    except BrokenPipeError:
                        pass
        finally:
            for proc, _ in procs.values():
                if proc.stdin is not None:
                    try:
                        proc.stdin.close()
                    except BrokenPipeError:
                        pass
                proc.wait()

        encoded_by_vid.clear()
        for vid, _, _, _ in specs:
            proc, out_path = procs[vid]
            if proc.returncode == 0 and out_path.is_file() and out_path.stat().st_size > 0:
                encoded_by_vid[vid] = {
                    "width": width,
                    "height": height,
                    "frame_count": len(video_frames),
                    "fps": JITTER_VIDEO_FPS,
                    "size_bytes": out_path.stat().st_size,
                }
        if len(encoded_by_vid) == len(specs):
            break

    videos: list[dict[str, Any]] = []
    video_artifacts: list[str] = []
    for vid, label, filename, scale_pair in specs:
        info = encoded_by_vid.get(vid)
        if info is None:
            continue
        staging_rel = Path(sequence) / "jitter" / filename
        rel_str = _artifact_rel_path(
            staging_rel,
            final_diagnostics_dir=final_diagnostics_dir,
            artifact_base_dir=artifact_base_dir,
        )
        video_artifacts.append(rel_str)
        entry: dict[str, Any] = {
            "variant_id": vid,
            "label": label,
            "jitter_scale": list(scale_pair) if scale_pair is not None else None,
            "artifact": rel_str,
            **info,
        }
        if scale_pair is None:
            entry["raw_state"] = raw_meta["raw_state"]
            entry["badge_label"] = raw_meta["badge_label"]
            entry["badge_tone"] = raw_meta["badge_tone"]
        videos.append(entry)
    return videos, video_artifacts


def _artifact_rel_path(
    staging_rel: Path,
    *,
    final_diagnostics_dir: Path,
    artifact_base_dir: Path | None,
) -> str:
    final_target = (final_diagnostics_dir / staging_rel).resolve()
    if artifact_base_dir is not None:
        resolved_base = artifact_base_dir.expanduser().resolve()
        if final_target == resolved_base or resolved_base in final_target.parents:
            return Path(os.path.relpath(final_target, resolved_base)).as_posix()
    return staging_rel.as_posix()


def attach_nss_diagnostics(
    report: ValidationReport,
    *,
    selected_diagnostics: Sequence[str],
    frames_selector: str = "auto",
    diagnostics_dir: Path,
    artifact_base_dir: Path | None = None,
    exposure_override: float | None = None,
) -> dict[str, dict[str, Any]]:
    if not selected_diagnostics:
        return {}
    dataset_root = Path(report.dataset).expanduser().resolve()
    if report.profile not in SUPPORTED_DIAGNOSTIC_PROFILES:
        raise DiagnosticError(
            f"Unsupported profile {report.profile!r}; supported profiles: "
            f"{', '.join(SUPPORTED_DIAGNOSTIC_PROFILES)}"
        )
    if SCALE_PATTERN.fullmatch(report.scale) is None:
        raise DiagnosticError("--scale must use dataset notation such as x2 or x1_7.")

    resolved_diag_dir = _validate_diagnostics_output_dir(dataset_root, diagnostics_dir)
    try:
        profile_data = load_profile(report.profile)
    except ProfileError as error:
        raise DiagnosticError(str(error)) from error

    effective_exposure_override = (
        exposure_override
        if exposure_override is not None
        else read_dataset_exposure_override(dataset_root)
    )

    results_by_sequence: dict[str, dict[str, Any]] = {}
    resolved_diag_dir.parent.mkdir(parents=True, exist_ok=True)
    staging = Path(
        tempfile.mkdtemp(prefix=f".{resolved_diag_dir.name}-", dir=resolved_diag_dir.parent)
    )
    wrote_any_files = False

    try:
        for seq_entry in report.sequences:
            sequence = str(seq_entry.get("sequence", ""))
            if SEQUENCE_PATTERN.fullmatch(sequence) is None:
                continue

            seq_errors = [
                f
                for f in report.findings
                if f.severity in ("fatal", "error")
                and (f.sequence is None or f.sequence == sequence)
            ]
            hard_corrupt_errors = [
                f for f in seq_errors if not _is_alignment_or_replayable_error(f)
            ]
            preflight_warnings = sum(
                f.severity == "warning" and (f.sequence is None or f.sequence == sequence)
                for f in report.findings
            )

            if hard_corrupt_errors:
                blocked_payload = _build_blocked_diagnostics_payload(
                    sequence=sequence,
                    selected_diagnostics=selected_diagnostics,
                    exposure_override=effective_exposure_override,
                    preflight_warnings=preflight_warnings,
                    blocking_findings=hard_corrupt_errors,
                    reason="Dataset preflight detected non-replayable metadata or EXR errors.",
                )
                seq_entry["nss_diagnostics"] = blocked_payload
                results_by_sequence[sequence] = blocked_payload
                continue

            try:
                dataset = _NssDataset(
                    dataset_root,
                    sequence,
                    report.scale,
                    profile_data,
                    effective_exposure_override,
                )
            except DiagnosticError as error:
                blocked_payload = _build_blocked_diagnostics_payload(
                    sequence=sequence,
                    selected_diagnostics=selected_diagnostics,
                    exposure_override=effective_exposure_override,
                    preflight_warnings=preflight_warnings,
                    blocking_findings=seq_errors,
                    reason=str(error),
                )
                seq_entry["nss_diagnostics"] = blocked_payload
                results_by_sequence[sequence] = blocked_payload
                continue

            usable_meta_frames = {
                f for f in dataset.available_frames if dataset.frame_has_usable_metadata(f)
            }
            aligned_set = usable_meta_frames & set(dataset.color_files)
            aligned_frames = sorted(aligned_set)

            has_alignment_errors = any(
                f.check_id in ALIGNMENT_ONLY_ERROR_CHECK_IDS
                or f.check_id.endswith(".frame_alignment")
                for f in seq_errors
            ) or (aligned_frames != dataset.available_frames)

            if not aligned_frames:
                blocked_payload = _build_blocked_diagnostics_payload(
                    sequence=sequence,
                    selected_diagnostics=selected_diagnostics,
                    exposure_override=effective_exposure_override,
                    preflight_warnings=preflight_warnings,
                    blocking_findings=seq_errors,
                    reason="No aligned frames with complete required inputs are available.",
                )
                seq_entry["nss_diagnostics"] = blocked_payload
                results_by_sequence[sequence] = blocked_payload
                continue

            window_mode = "aligned_subset" if has_alignment_errors else "full_timeline"
            if window_mode == "aligned_subset" and frames_selector == "auto":
                selected_frames = _select_contiguous_aligned_window(aligned_frames)
            else:
                selected_frames = _frame_selector(frames_selector, aligned_frames)

            seq_payload, seq_wrote_files = _generate_sequence_artifacts(
                dataset=dataset,
                sequence=sequence,
                seq_entry=seq_entry,
                selected_diagnostics=selected_diagnostics,
                selected_frames=selected_frames,
                aligned_frames=aligned_frames,
                window_mode=window_mode,
                preflight_warnings=preflight_warnings,
                staging_root=staging,
                final_diagnostics_dir=resolved_diag_dir,
                artifact_base_dir=artifact_base_dir,
            )
            wrote_any_files = wrote_any_files or seq_wrote_files
            seq_entry["nss_diagnostics"] = seq_payload
            results_by_sequence[sequence] = seq_payload

        if wrote_any_files:
            staging.rename(resolved_diag_dir)
    finally:
        if staging.exists():
            shutil.rmtree(staging, ignore_errors=True)

    return results_by_sequence


def _build_blocked_diagnostics_payload(
    *,
    sequence: str,
    selected_diagnostics: Sequence[str],
    exposure_override: float | None,
    preflight_warnings: int,
    blocking_findings: Sequence[Finding],
    reason: str,
) -> dict[str, Any]:
    return {
        "schema_version": DIAGNOSTIC_SCHEMA_VERSION,
        "status": "blocked",
        "sequence": sequence,
        "window_mode": "blocked",
        "selected_diagnostics": list(selected_diagnostics),
        "selected_frames": [],
        "aligned_frame_count": 0,
        "exposure": {
            "source": "config.json" if exposure_override is not None else "sequence metadata",
            "override": exposure_override is not None,
            "value": exposure_override,
        },
        "summary": {
            "frames": 0,
            "artifacts": 0,
            "warnings": preflight_warnings,
            "warning_counts": {
                "preflight": preflight_warnings,
                "diagnostic": 0,
                "total": preflight_warnings,
            },
        },
        "warnings": [],
        "artifacts": [],
        "aggregate": {},
        "frames": [],
        "interpretation": {
            "overall": {
                "assessment": "preflight_blocked",
                "meaning": reason,
                "next_step": "Resolve the blocking dataset validation errors before inspecting visual diagnostics.",
            },
            "blocking_errors": [
                {
                    "check_id": finding.check_id,
                    "frame": finding.frame,
                    "path": finding.path,
                    "message": finding.message,
                }
                for finding in blocking_findings
            ],
            "limitations": [
                "Visual diagnostics were skipped because required dataset inputs failed preflight.",
            ],
        },
    }


def _generate_sequence_artifacts(
    *,
    dataset: _NssDataset,
    sequence: str,
    seq_entry: dict[str, Any],
    selected_diagnostics: Sequence[str],
    selected_frames: list[int],
    aligned_frames: list[int],
    window_mode: str,
    preflight_warnings: int,
    staging_root: Path,
    final_diagnostics_dir: Path,
    artifact_base_dir: Path | None,
) -> tuple[dict[str, Any], bool]:
    warnings: list[dict[str, Any]] = []
    frame_results: list[dict[str, Any]] = []
    artifacts: list[str] = []
    aggregate_histogram = np.zeros(HISTOGRAM_BINS, dtype=np.int64)
    aggregate_histogram_samples = 0
    aggregate_dark_pixels = 0
    aggregate_bright_pixels = 0
    aggregate_non_finite_pixels = 0
    aggregate_negative_pixels = 0

    for frame in selected_frames:
        state = dataset.frame_state(frame)
        result: dict[str, Any] = {
            "frame": frame,
            "exposure": state.exposure,
            "exposure_source": state.exposure_source,
            "jitter_source": state.jitter_source,
            "jitter_pixels": {
                "x": state.jitter_pixels[0],
                "y": state.jitter_pixels[1],
            },
        }

        if "histogram" in selected_diagnostics:
            histogram, histogram_result = _histogram_metrics(state)
            staging_rel = Path(sequence) / "histogram" / f"frame_{frame:04d}.png"
            _save_histogram(state, histogram, staging_root / staging_rel)
            rel_str = _artifact_rel_path(
                staging_rel,
                final_diagnostics_dir=final_diagnostics_dir,
                artifact_base_dir=artifact_base_dir,
            )
            histogram_result["artifact"] = rel_str
            histogram_result["panel_order"] = [
                "tonemapped_input",
                "luminance_histogram",
            ]
            aggregate_histogram += histogram
            aggregate_histogram_samples += histogram_result["sample_count"]
            aggregate_dark_pixels += histogram_result["dark_pixels"]
            aggregate_bright_pixels += histogram_result["bright_pixels"]
            aggregate_non_finite_pixels += histogram_result["non_finite_pixels"]
            aggregate_negative_pixels += histogram_result["negative_input_pixels"]
            result["histogram"] = histogram_result
            artifacts.append(rel_str)

        frame_results.append(result)

    aggregate: dict[str, Any] = {}
    if "jitter" in selected_diagnostics:
        has_seq_nonzero_jitter = any(
            any(abs(c) > 1e-6 for c in dataset._jitter_pixels(dataset.frames[frame], 1, 1)[1])
            for frame in aligned_frames
            if frame in dataset.frames
        )
        raw_meta = _classify_raw_jitter_input(
            seq_entry, has_nonzero_jitter=has_seq_nonzero_jitter
        )
        jitter_videos, jitter_video_artifacts = _generate_jitter_videos(
            dataset=dataset,
            sequence=sequence,
            aligned_frames=aligned_frames,
            seq_entry=seq_entry,
            staging_root=staging_root,
            final_diagnostics_dir=final_diagnostics_dir,
            artifact_base_dir=artifact_base_dir,
        )
        artifacts.extend(jitter_video_artifacts)
        aggregate["jitter"] = {
            "videos": jitter_videos,
            "video_frame_count": jitter_videos[0]["frame_count"] if jitter_videos else 0,
            "fps": JITTER_VIDEO_FPS,
            "raw_state": raw_meta["raw_state"],
            "has_nonzero_jitter": has_seq_nonzero_jitter,
            "interpretation": (
                "Inspect the raw unjittered input video alongside the documented [1, 1] "
                "zero-jitter reference to confirm frame-to-frame stability."
                if raw_meta["raw_state"] == "unjittered" and not has_seq_nonzero_jitter
                else "Compare the raw input video against the documented [1, 1] and variant "
                "JitterScale unjittered videos to visually verify sub-pixel camera shake removal."
            ),
        }
    if "histogram" in selected_diagnostics:
        staging_rel = Path(sequence) / "histogram" / "aggregate.png"
        _write_png(staging_root / staging_rel, _histogram_chart(aggregate_histogram))
        agg_rel_str = _artifact_rel_path(
            staging_rel,
            final_diagnostics_dir=final_diagnostics_dir,
            artifact_base_dir=artifact_base_dir,
        )
        artifacts.append(agg_rel_str)
        aggregate["histogram"] = {
            "artifact": agg_rel_str,
            "sample_count": aggregate_histogram_samples,
            "non_finite_pixels": aggregate_non_finite_pixels,
            "negative_input_pixels": aggregate_negative_pixels,
            "dark_pixels": aggregate_dark_pixels,
            "bright_pixels": aggregate_bright_pixels,
            "dark_fraction": (
                aggregate_dark_pixels / aggregate_histogram_samples
                if aggregate_histogram_samples
                else None
            ),
            "bright_fraction": (
                aggregate_bright_pixels / aggregate_histogram_samples
                if aggregate_histogram_samples
                else None
            ),
            "bins": aggregate_histogram.astype(int).tolist(),
        }

    overall_assessment = (
        "aligned_subset_diagnostics_generated"
        if window_mode == "aligned_subset"
        else "diagnostics_generated_with_warnings"
        if warnings or preflight_warnings
        else "diagnostics_generated_without_warnings"
    )
    overall_meaning = (
        f"Visual diagnostics were generated on an in-memory aligned subset of "
        f"{len(selected_frames)} frame(s) ({selected_frames[0]}..{selected_frames[-1]}) "
        "because the full dataset had frame-alignment errors."
        if window_mode == "aligned_subset"
        else "Diagnostics were generated, and one or more preflight or heuristic warnings require follow-up."
        if warnings or preflight_warnings
        else "Diagnostics were generated without triggering configured heuristic warnings. "
        "This does not prove that integration behavior or final image quality is correct."
    )
    interpretation: dict[str, Any] = {
        "overall": {
            "assessment": overall_assessment,
            "meaning": overall_meaning,
            "next_step": "Inspect the exposure histogram and jitter comparison videos in index.html.",
        },
        "limitations": [
            "These diagnostics use captured inputs and public approximations, not exact NSS runtime state.",
            "Scene motion, animation, occlusion, transparency, lighting, and capture noise can affect image metrics.",
            "Heuristic warnings identify evidence to investigate and do not establish a root cause by themselves.",
        ],
    }
    if "jitter" in selected_diagnostics:
        jitter_agg = aggregate.get("jitter", {})
        jitter_videos_list = jitter_agg.get("videos", [])
        has_seq_nonzero_jitter = bool(jitter_agg.get("has_nonzero_jitter"))
        raw_meta = _classify_raw_jitter_input(
            seq_entry, has_nonzero_jitter=has_seq_nonzero_jitter
        )
        doc_phrase = (
            "documented [1, 1] unjittered"
            if has_seq_nonzero_jitter
            else "documented [1, 1] zero-jitter reference"
        )
        extra_variants = sum(
            1
            for v in jitter_videos_list
            if v.get("variant_id") not in ("raw_jittered", "documented_1_1")
        )
        detail_clause = (
            f"({raw_meta['phrase']}, {doc_phrase}, and {extra_variants} variant JitterScale unjittered)"
            if extra_variants > 0
            else f"({raw_meta['phrase']} and {doc_phrase})"
        )
        interpretation["jitter"] = {
            "assessment": (
                "jitter_comparison_videos_generated"
                if jitter_videos_list
                else "jitter_videos_unavailable"
            ),
            "meaning": (
                f"Generated {len(jitter_videos_list)} jitter visualization video(s) {detail_clause}."
                if jitter_videos_list
                else "Jitter visualization videos could not be encoded (fewer than 2 aligned frames or ffmpeg unavailable)."
            ),
            "does_not_mean": (
                "Intentional capture jitter is a defect, or that final NSS image quality is proven correct."
            ),
            "evidence": {
                "video_count": len(jitter_videos_list),
                "raw_state": raw_meta["raw_state"],
                "variants": [v.get("variant_id") for v in jitter_videos_list],
            },
        }
    if "histogram" in selected_diagnostics:
        interpretation["histogram"] = _histogram_interpretation(aggregate)

    payload: dict[str, Any] = {
        "schema_version": DIAGNOSTIC_SCHEMA_VERSION,
        "status": "generated",
        "sequence": sequence,
        "window_mode": window_mode,
        "selected_diagnostics": list(selected_diagnostics),
        "selected_frames": selected_frames,
        "aligned_frame_count": len(aligned_frames),
        "exposure": {
            "source": (
                "config.json"
                if dataset.exposure_override is not None
                else "sequence metadata"
            ),
            "override": dataset.exposure_override is not None,
            "value": dataset.exposure_override,
        },
        "summary": {
            "frames": len(selected_frames),
            "artifacts": len(artifacts),
            "warnings": preflight_warnings + len(warnings),
            "warning_counts": {
                "preflight": preflight_warnings,
                "diagnostic": len(warnings),
                "total": preflight_warnings + len(warnings),
            },
        },
        "warnings": warnings,
        "artifacts": artifacts,
        "aggregate": aggregate,
        "frames": frame_results,
        "interpretation": interpretation,
    }
    return payload, bool(artifacts)
