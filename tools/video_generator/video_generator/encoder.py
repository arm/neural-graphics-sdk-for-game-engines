# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

import json
import math
import re
import shutil
import subprocess
import tempfile
from pathlib import Path
from typing import Any, Callable, Iterator, Sequence

import numpy as np
import OpenEXR


SUPPORTED_EXTENSIONS = (".exr", ".png", ".jpg", ".jpeg")
TONEMAP_MODES = ("karis", "reinhard", "none")
# Mirrored in replay to keep it independent of this package's image dependencies.
DEFAULT_NFRU_EXPOSURE = math.exp(2.0)
MAX_FP16 = 65504.0
# Aligned with dataset-validator; both tools remain independently importable.
MAX_IMAGE_PIXELS = 64 * 1024 * 1024
NATURAL_SPLIT_RE = re.compile(r"([0-9]+)")

# Minimal 5x7 bitmap glyphs for stamping variant IDs onto comparison grid tiles.
_FONT_5X7: dict[str, tuple[str, ...]] = {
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
    "_": ("00000", "00000", "00000", "00000", "00000", "00000", "11111"),
    "-": ("00000", "00000", "00000", "11111", "00000", "00000", "00000"),
    ".": ("00000", "00000", "00000", "00000", "00000", "01100", "01100"),
    ":": ("00000", "01100", "01100", "00000", "01100", "01100", "00000"),
    " ": ("00000", "00000", "00000", "00000", "00000", "00000", "00000"),
}


class VideoError(ValueError):
    pass


def _natural_sort_key(path: Path) -> tuple[Any, ...]:
    stem = path.stem
    if stem.isdigit():
        return (0, int(stem), path.name)
    parts: list[Any] = [1]
    for token in NATURAL_SPLIT_RE.split(stem):
        parts.append(int(token) if token.isdigit() else token.lower())
    parts.append(path.name)
    return tuple(parts)


def collect_ordered_frames(input_dir: Path) -> tuple[list[Path], str]:
    resolved = input_dir.expanduser().resolve()
    if not resolved.is_dir():
        raise VideoError(f"Input image directory does not exist: {resolved}")

    files = [p for p in resolved.iterdir() if p.is_file() and not p.name.startswith(".")]
    if not files:
        raise VideoError(f"Input directory contains no image files: {resolved}")

    unsupported = sorted({p.suffix.lower() for p in files if p.suffix.lower() not in SUPPORTED_EXTENSIONS})
    if unsupported:
        raise VideoError(
            f"Input directory {resolved} contains unsupported file extensions: {unsupported}; "
            f"supported extensions: {list(SUPPORTED_EXTENSIONS)}"
        )

    extensions = {p.suffix.lower() for p in files}
    normalized_exts = {".jpg" if ext == ".jpeg" else ext for ext in extensions}
    if len(normalized_exts) > 1:
        raise VideoError(
            f"Input directory {resolved} mixes multiple image formats: {sorted(extensions)}"
        )

    ordered = sorted(files, key=_natural_sort_key)
    return ordered, next(iter(normalized_exts))


def _linear_to_srgb_u8(linear: np.ndarray) -> np.ndarray:
    clamped = np.clip(linear, 0.0, 1.0)
    srgb = np.where(
        clamped <= 0.0031308,
        clamped * 12.92,
        1.055 * np.power(clamped, 1.0 / 2.4) - 0.055,
    )
    return np.rint(np.clip(srgb, 0.0, 1.0) * 255.0).astype(np.uint8)


def _tonemap_hdr(
    rgb: np.ndarray,
    *,
    tonemap: str = "karis",
    exposure: float = 1.0,
) -> np.ndarray:
    if tonemap not in TONEMAP_MODES:
        raise VideoError(f"Unsupported tonemap mode {tonemap!r}; choose from {TONEMAP_MODES}")
    if not math.isfinite(exposure) or exposure <= 0.0:
        raise VideoError(f"Exposure must be finite and positive, got {exposure!r}")

    scaled = np.nan_to_num(
        rgb.astype(np.float32) * float(exposure),
        nan=0.0,
        posinf=MAX_FP16,
        neginf=0.0,
    )
    scaled = np.clip(scaled, 0.0, MAX_FP16)

    if tonemap == "karis":
        luma = (
            0.2126 * scaled[..., 0]
            + 0.7152 * scaled[..., 1]
            + 0.0722 * scaled[..., 2]
        )[..., None]
        mapped = scaled / (1.0 + np.maximum(luma, 0.0))
    elif tonemap == "reinhard":
        mapped = scaled / (1.0 + scaled)
    else:
        mapped = np.clip(scaled, 0.0, 1.0)

    return _linear_to_srgb_u8(mapped)


def _validate_image_dimensions(width: int, height: int, path: Path) -> None:
    if width <= 0 or height <= 0 or width > MAX_IMAGE_PIXELS // height:
        raise VideoError(
            f"Frame {path} dimensions {width}x{height} exceed the pixel limit "
            f"({MAX_IMAGE_PIXELS}) or are invalid"
        )


def load_frame_rgb8(
    path: Path,
    *,
    tonemap: str = "karis",
    exposure: float = 1.0,
) -> np.ndarray:
    suffix = path.suffix.lower()
    if suffix == ".exr":
        try:
            with OpenEXR.File(str(path), header_only=True) as header:
                if not header.parts:
                    raise VideoError(f"EXR frame {path} has no image parts")
                total_pixels = 0
                for index, part in enumerate(header.parts):
                    minimum, maximum = part.header["dataWindow"]
                    part_width = int(maximum[0]) - int(minimum[0]) + 1
                    part_height = int(maximum[1]) - int(minimum[1]) + 1
                    _validate_image_dimensions(part_width, part_height, path)
                    total_pixels += part_width * part_height
                    if total_pixels > MAX_IMAGE_PIXELS:
                        raise VideoError(f"EXR frame {path} exceeds the total pixel limit")
                    if index == 0:
                        width, height = part_width, part_height
            with OpenEXR.File(str(path), separate_channels=True) as exr_file:
                channels = exr_file.channels()
                if not {"R", "G", "B"} <= set(channels):
                    if "R" in channels:
                        r_arr = np.asarray(channels["R"].pixels, dtype=np.float32)
                        if r_arr.shape != (height, width):
                            raise VideoError(f"EXR file {path} has inconsistent channel dimensions")
                        rgb = np.stack((r_arr, r_arr, r_arr), axis=-1)
                    else:
                        raise VideoError(
                            f"EXR file {path} is missing required R, G, B channels (found {sorted(channels)})"
                        )
                else:
                    r_arr = np.asarray(channels["R"].pixels, dtype=np.float32)
                    g_arr = np.asarray(channels["G"].pixels, dtype=np.float32)
                    b_arr = np.asarray(channels["B"].pixels, dtype=np.float32)
                    if r_arr.shape != g_arr.shape or r_arr.shape != b_arr.shape or r_arr.shape != (height, width):
                        raise VideoError(f"EXR file {path} has inconsistent channel shapes")
                    rgb = np.stack((r_arr, g_arr, b_arr), axis=-1)
        except VideoError:
            raise
        except Exception as error:
            raise VideoError(f"Cannot read OpenEXR frame {path}: {error}") from error

        if not np.all(np.isfinite(rgb)):
            raise VideoError(f"EXR frame {path} contains NaN or infinite pixel values")
        return _tonemap_hdr(rgb, tonemap=tonemap, exposure=exposure)

    if suffix in (".png", ".jpg", ".jpeg"):
        try:
            from PIL import Image

            with Image.open(path) as img:
                _validate_image_dimensions(*img.size, path)
                rgb_img = img.convert("RGB")
                arr = np.asarray(rgb_img, dtype=np.uint8)
                if arr.ndim != 3 or arr.shape[2] != 3 or arr.shape[0] == 0 or arr.shape[1] == 0:
                    raise VideoError(f"Invalid image dimensions in {path}")
                return arr.copy()
        except VideoError:
            raise
        except Exception as error:
            raise VideoError(f"Cannot decode image frame {path}: {error}") from error

    raise VideoError(f"Unsupported image extension {suffix!r} for {path}")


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


def _stamp_label(image: np.ndarray, label: str, scale: int = 2) -> np.ndarray:
    out = image.copy()
    height, width, _ = out.shape
    text = label.upper()[:40]
    char_w = 6 * scale
    char_h = 7 * scale
    margin = 6
    box_w = min(width, margin * 2 + len(text) * char_w)
    box_h = min(height, margin * 2 + char_h)
    out[:box_h, :box_w] = (out[:box_h, :box_w].astype(np.uint16) // 3).astype(np.uint8)

    cursor_x = margin
    cursor_y = margin
    for ch in text:
        glyph = _FONT_5X7.get(ch, _FONT_5X7[" "])
        for row_idx, row_bits in enumerate(glyph):
            for col_idx, bit in enumerate(row_bits):
                if bit != "1":
                    continue
                y0 = cursor_y + row_idx * scale
                x0 = cursor_x + col_idx * scale
                y1 = min(height, y0 + scale)
                x1 = min(width, x0 + scale)
                if y0 < height and x0 < width:
                    out[y0:y1, x0:x1] = (240, 240, 240)
        cursor_x += char_w
        if cursor_x + char_w > width:
            break
    return out


def _encode_frames_with_ffmpeg(
    frames: Callable[[], Iterator[np.ndarray]],
    output_path: Path,
    fps: int,
) -> dict[str, Any]:
    if fps <= 0:
        raise VideoError(f"FPS must be a positive integer, got {fps}")

    ffmpeg_bin = shutil.which("ffmpeg")
    if ffmpeg_bin is None:
        raise VideoError("ffmpeg executable was not found in PATH")

    output_path = output_path.expanduser().resolve()
    output_path.parent.mkdir(parents=True, exist_ok=True)
    stderr_text = ""
    for codec_args in (
        ["-c:v", "libx264", "-pix_fmt", "yuv420p", "-crf", "18", "-preset", "fast"],
        ["-c:v", "mpeg4", "-pix_fmt", "yuv420p", "-q:v", "2"],
    ):
        iterator = frames()
        first_frame = next(iterator, None)
        if first_frame is None:
            raise VideoError("No frames to encode")
        first_frame = _pad_even_dimensions(first_frame)
        height, width, _ = first_frame.shape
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
        ]
        with tempfile.TemporaryDirectory(prefix=".video-", dir=output_path.parent) as tmp:
            temporary_output = Path(tmp) / output_path.name
            with tempfile.TemporaryFile() as errors:
                with subprocess.Popen(
                    [*cmd, str(temporary_output)], stdin=subprocess.PIPE,
                    stdout=subprocess.DEVNULL, stderr=errors,
                ) as proc:
                    frame_count = 0
                    broken_pipe = False
                    try:
                        if proc.stdin is None:
                            raise VideoError("ffmpeg input pipe was not created")
                        proc.stdin.write(first_frame.tobytes())
                        frame_count += 1
                        for frame in iterator:
                            padded = _pad_even_dimensions(frame)
                            if padded.shape != first_frame.shape:
                                raise VideoError("Inconsistent frame resolution during video encoding")
                            proc.stdin.write(padded.tobytes())
                            frame_count += 1
                    except BrokenPipeError:
                        broken_pipe = True
                    except (VideoError, OSError):
                        proc.kill()
                        raise
                    finally:
                        if proc.stdin is not None:
                            try:
                                proc.stdin.close()
                            except BrokenPipeError:
                                broken_pipe = True
                    return_code = proc.wait()
                errors.seek(0)
                stderr_text = errors.read().decode("utf-8", errors="replace")
            if (
                return_code == 0 and not broken_pipe
                and temporary_output.is_file() and temporary_output.stat().st_size > 0
            ):
                temporary_output.replace(output_path)
                return {
                    "output_path": str(output_path),
                    "width": width,
                    "height": height,
                    "frame_count": frame_count,
                    "fps": fps,
                    "codec": codec_args[1],
                    "size_bytes": output_path.stat().st_size,
                }

    raise VideoError(f"ffmpeg failed to encode MP4 {output_path}: {stderr_text.strip()}")


def _is_positive_finite_float(value: Any) -> bool:
    try:
        return (
            isinstance(value, (int, float))
            and not isinstance(value, bool)
            and math.isfinite(float(value))
            and float(value) > 0.0
        )
    except OverflowError:
        return False


def _resolve_frame_exposures(
    dataset_root: Path | None, sequence: str, sample: str, *, use_config: bool = True,
) -> dict[int, float]:
    if dataset_root is None:
        return {}
    config_path = dataset_root / "config.json"
    sequence_path = dataset_root / f"{sequence}.json"
    try:
        if use_config and config_path.is_file():
            config = json.loads(config_path.read_text(encoding="utf-8"))
            if isinstance(config, dict) and _is_positive_finite_float(config.get("Exposure")):
                return {}
        if not sequence_path.is_file():
            return {}
        metadata = json.loads(sequence_path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise VideoError(f"Cannot read frame exposure metadata: {error}") from error
    frames = metadata.get("Frames", []) if isinstance(metadata, dict) else []
    if not isinstance(frames, list):
        raise VideoError("Frame exposure metadata Frames must be an array")
    values: dict[int, float] = {}
    for position, frame in enumerate(frames):
        if not isinstance(frame, dict):
            raise VideoError("Frame exposure metadata entries must be JSON objects")
        index = frame.get("Frame", frame.get("FrameNumber", position))
        if not isinstance(index, int) or isinstance(index, bool) or index < 0 or index in values:
            raise VideoError("Frame exposure indices must be unique non-negative integers")
        if "Frame" in frame and "FrameNumber" in frame and frame["Frame"] != frame["FrameNumber"]:
            raise VideoError("Frame exposure Frame and FrameNumber indices must agree")
        raw = frame.get("Exposure", 1.0)
        if not isinstance(raw, (int, float)) or isinstance(raw, bool):
            raise VideoError(f"Frame {index} Exposure must be numeric")
        try:
            numeric_exposure = float(raw)
        except OverflowError as error:
            raise VideoError(f"Frame {index} Exposure is outside the supported numeric range") from error
        if not math.isfinite(numeric_exposure):
            raise VideoError(f"Frame {index} Exposure must be finite")
        if numeric_exposure > 0.0:
            values[index] = numeric_exposure
        elif sample == "nfru":
            values[index] = DEFAULT_NFRU_EXPOSURE
        else:
            raise VideoError(f"Frame {index} Exposure must be finite and positive")
    return values if len(set(values.values())) > 1 else {}


def _frame_exposure(path: Path, fallback: float, frame_exposures: dict[int, float]) -> float:
    return frame_exposures.get(int(path.stem), fallback) if path.stem.isdigit() else fallback


def _resolve_dataset_exposure(
    dataset_root: Path | None,
    sequence: str = "0000",
    sample: str = "nss",
    *,
    use_config: bool = True,
) -> float:
    fallback = DEFAULT_NFRU_EXPOSURE if sample == "nfru" else 1.0
    if dataset_root is None or not dataset_root.is_dir():
        return 1.0
    config_path = dataset_root / "config.json"
    if use_config and config_path.is_file():
        try:
            cfg = json.loads(config_path.read_text(encoding="utf-8"))
            if isinstance(cfg, dict) and _is_positive_finite_float(cfg.get("Exposure")):
                return float(cfg["Exposure"])
        except (OSError, UnicodeDecodeError, json.JSONDecodeError):
            pass

    seq_path = dataset_root / f"{sequence}.json"
    if seq_path.is_file():
        try:
            meta = json.loads(seq_path.read_text(encoding="utf-8"))
            frames = meta.get("Frames") if isinstance(meta, dict) else None
            if isinstance(frames, list):
                positive_values: list[float] = []
                has_non_positive = False
                for frame in frames:
                    if not isinstance(frame, dict) or "Exposure" not in frame:
                        continue
                    exp_val = frame.get("Exposure")
                    if isinstance(exp_val, (int, float)) and not isinstance(exp_val, bool):
                        try:
                            numeric_exposure = float(exp_val)
                        except OverflowError as error:
                            raise VideoError("Dataset Exposure is outside the supported numeric range") from error
                        if numeric_exposure <= 0.0:
                            has_non_positive = True
                        elif math.isfinite(numeric_exposure):
                            positive_values.append(numeric_exposure)
                if positive_values and not has_non_positive:
                    return positive_values[0]
                if has_non_positive:
                    return fallback
        except (OSError, UnicodeDecodeError, json.JSONDecodeError):
            pass
    return 1.0


def _resolve_nfru_effective_tonemap(
    tonemap: str,
    *,
    nfru_tonemapped: bool,
    dataset_is_ldr: bool,
) -> str:
    if tonemap != "auto":
        return tonemap
    return "none" if (nfru_tonemapped or dataset_is_ldr) else "reinhard"


def _probe_nfru_dir_is_ldr(directory: Path, root: Path | None) -> bool:
    if root is not None and not _is_confined_dir(directory, root):
        return False
    if directory.is_symlink() or not directory.is_dir():
        return False
    try:
        probe_files, _ = collect_ordered_frames(directory)
        return _is_ldr_exr_paths(probe_files)
    except VideoError:
        return False


def _resolve_input_dir_tonemap_and_exposure(
    input_dir: Path,
    tonemap: str,
    exposure: float | None,
) -> tuple[str, float, dict[int, float]]:
    if tonemap not in (*TONEMAP_MODES, "auto"):
        raise VideoError(f"Unsupported tonemap mode {tonemap!r}; choose from {(*TONEMAP_MODES, 'auto')}")
    if exposure is not None and not _is_positive_finite_float(exposure):
        raise VideoError(f"Exposure must be finite and positive, got {exposure!r}")
    if tonemap != "auto" and exposure is not None:
        return tonemap, float(exposure), {}

    resolved_dir = input_dir.expanduser().resolve()
    seq = resolved_dir.name if resolved_dir.name.isdigit() else "0000"
    parent_name = resolved_dir.parent.name if resolved_dir.parent != resolved_dir else ""

    # Case 1: Replay variant output directory (.../results/<variant_id>/output/<nss_x2|nfru_x2>/<seq>)
    if (
        len(resolved_dir.parents) >= 3
        and resolved_dir.parents[1].name == "output"
        and (parent_name.startswith("nss_") or parent_name.startswith("nfru_"))
    ):
        sample = "nfru" if parent_name.startswith("nfru_") else "nss"
        variant_dir = resolved_dir.parents[2]
        cfg: dict[str, Any] = {}
        cfg_path = variant_dir / "config.json"
        if cfg_path.is_file():
            try:
                loaded_cfg = json.loads(cfg_path.read_text(encoding="utf-8"))
                if isinstance(loaded_cfg, dict):
                    cfg = loaded_cfg
            except (OSError, UnicodeDecodeError, json.JSONDecodeError):
                pass
        dataset_root: Path | None = None
        manifest_input_cs: str | None = None
        manifest_path = variant_dir.parent / "replay-manifest.json"
        if manifest_path.is_file():
            try:
                manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
                if isinstance(manifest, dict):
                    if isinstance(manifest.get("dataset"), str):
                        dataset_root = Path(manifest["dataset"]).expanduser().resolve()
                    if isinstance(manifest.get("input_color_space"), str):
                        manifest_input_cs = manifest["input_color_space"]
            except (OSError, UnicodeDecodeError, json.JSONDecodeError):
                pass
        scene_exp = (
            float(cfg["Exposure"])
            if _is_positive_finite_float(cfg.get("Exposure"))
            else _resolve_dataset_exposure(dataset_root, seq, sample, use_config=False)
        )
        nfru_tonemapped = bool(cfg.get("Tonemap", True)) if sample == "nfru" else False
        nfru_input_ldr = False
        if sample == "nfru" and not nfru_tonemapped:
            if manifest_input_cs == "ldr":
                nfru_input_ldr = True
            elif manifest_input_cs is None and dataset_root is not None:
                nfru_input_ldr = _probe_nfru_dir_is_ldr(dataset_root / "ground_truth" / seq, dataset_root)
        eff_tonemap = (
            ("karis" if tonemap == "auto" else tonemap)
            if sample == "nss"
            else _resolve_nfru_effective_tonemap(
                tonemap, nfru_tonemapped=nfru_tonemapped, dataset_is_ldr=nfru_input_ldr
            )
        )
        eff_exposure = (
            float(exposure)
            if exposure is not None
            else (1.0 if eff_tonemap == "none" else scene_exp)
        )
        frame_exposures = (
            _resolve_frame_exposures(dataset_root, seq, sample, use_config=False)
            if exposure is None and eff_tonemap != "none" and "Exposure" not in cfg else {}
        )
        if sample == "nfru":
            frame_exposures = {index - 1: value for index, value in frame_exposures.items() if index > 0}
        return eff_tonemap, eff_exposure, frame_exposures

    # Case 2: Directory inside a source dataset with <seq>.json in an ancestor directory
    for cand_root in resolved_dir.parents:
        if (cand_root / f"{seq}.json").is_file():
            if parent_name.startswith("nfru_"):
                cfg_data: dict[str, Any] = {}
                cfg_file = cand_root / "config.json"
                if cfg_file.is_file():
                    try:
                        loaded = json.loads(cfg_file.read_text(encoding="utf-8"))
                        if isinstance(loaded, dict):
                            cfg_data = loaded
                    except (OSError, UnicodeDecodeError, json.JSONDecodeError):
                        pass
                nfru_tonemapped = bool(cfg_data.get("Tonemap", True))
                nfru_input_ldr = (
                    _probe_nfru_dir_is_ldr(cand_root / "ground_truth" / seq, cand_root)
                    if not nfru_tonemapped
                    else False
                )
                eff_tonemap = _resolve_nfru_effective_tonemap(
                    tonemap, nfru_tonemapped=nfru_tonemapped, dataset_is_ldr=nfru_input_ldr
                )
                eff_exposure = (
                    float(exposure)
                    if exposure is not None
                    else (1.0 if eff_tonemap == "none" else _resolve_dataset_exposure(cand_root, seq, "nfru"))
                )
                frame_exposures = (
                    _resolve_frame_exposures(cand_root, seq, "nfru")
                    if exposure is None and eff_tonemap != "none" else {}
                )
                return eff_tonemap, eff_exposure, {
                    index - 1: value for index, value in frame_exposures.items() if index > 0
                }
            is_nfru = (
                ((cand_root / "x2" / "motion_m2" / seq).is_dir() or (cand_root / "x2" / "motion_t-2" / seq).is_dir())
                and not (cand_root / "x2" / "color" / seq).is_dir()
                and not (cand_root / "x2" / "colour" / seq).is_dir()
            )
            sample = "nfru" if is_nfru else "nss"
            scene_exp = _resolve_dataset_exposure(cand_root, seq, sample)
            if sample == "nfru":
                nfru_input_ldr = _probe_nfru_dir_is_ldr(resolved_dir, cand_root)
                eff_tonemap = _resolve_nfru_effective_tonemap(
                    tonemap, nfru_tonemapped=False, dataset_is_ldr=nfru_input_ldr
                )
            else:
                eff_tonemap = "karis" if tonemap == "auto" else tonemap
            eff_exposure = (
                float(exposure)
                if exposure is not None
                else (1.0 if eff_tonemap == "none" else scene_exp)
            )
            frame_exposures = (
                _resolve_frame_exposures(cand_root, seq, sample)
                if exposure is None and eff_tonemap != "none" else {}
            )
            return eff_tonemap, eff_exposure, frame_exposures

    eff_tonemap = "karis" if tonemap == "auto" else tonemap
    eff_exposure = float(exposure) if exposure is not None else 1.0
    return eff_tonemap, eff_exposure, {}


def _is_confined_dir(candidate: Path, root: Path) -> bool:
    """Verify candidate is a real directory under root with no symlink components along the path."""
    resolved_root = root.expanduser().resolve()
    try:
        rel = candidate.relative_to(root)
    except ValueError:
        try:
            rel = candidate.relative_to(resolved_root)
            current = resolved_root
        except ValueError:
            return False
    else:
        current = root
    for part in rel.parts:
        current = current / part
        if current.is_symlink():
            return False
    if not candidate.is_dir() or candidate.is_symlink():
        return False
    try:
        resolved_cand = candidate.resolve()
        resolved_cand.relative_to(resolved_root)
    except (OSError, ValueError):
        return False
    return True


def _read_bounded_exr_rgb(path: Path) -> tuple[np.ndarray, bool] | None:
    """Read R/G/B channels from an EXR after verifying dimension bounds; returns (raw_rgb, is_fp16)."""
    try:
        with OpenEXR.File(str(path), header_only=True) as header:
            if not header.parts:
                return None
            minimum, maximum = header.parts[0].header["dataWindow"]
            width = int(maximum[0]) - int(minimum[0]) + 1
            height = int(maximum[1]) - int(minimum[1]) + 1
            if width <= 0 or height <= 0 or width > MAX_IMAGE_PIXELS // height:
                return None
        with OpenEXR.File(str(path), separate_channels=True) as image:
            channels = image.channels()
            if not ({"R", "G", "B"} <= set(channels)):
                return None
            planes = [np.asarray(channels[c].pixels) for c in ("R", "G", "B")]
            if any(p.ndim != 2 or p.shape != (height, width) for p in planes):
                return None
            is_fp16 = all(p.dtype == np.float16 for p in planes)
            return np.stack(planes, axis=-1), is_fp16
    except Exception:
        return None


def _is_ldr_exr_paths(paths: Sequence[Path]) -> bool:
    exrs = [p for p in paths if p.suffix.lower() == ".exr" and p.is_file() and not p.is_symlink()]
    if not exrs:
        return False
    sample_indices = sorted({0, len(exrs) // 2, len(exrs) - 1})
    min_val = math.inf
    max_val = -math.inf
    q8_fracs: list[float] = []
    q10_fracs: list[float] = []
    unique_255: set[int] = set()
    sampled = 0
    for idx in sample_indices:
        loaded = _read_bounded_exr_rgb(exrs[idx])
        if loaded is None:
            continue
        raw_rgb, is_fp16 = loaded
        rgb = raw_rgb.astype(np.float32)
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
        unique_255.update(int(v) for v in np.unique(np.rint(np.clip(finite, 0.0, 1.0) * 255.0).astype(np.int32)))
    if sampled == 0:
        return False
    return (
        min_val >= -0.001
        and max_val <= 1.001
        and len(unique_255) >= 8
        and (float(np.mean(q8_fracs)) >= 0.98 or float(np.mean(q10_fracs)) >= 0.98)
    )


def _exr_paths_max_value(paths: Sequence[Path]) -> float | None:
    exrs = [p for p in paths if p.suffix.lower() == ".exr" and p.is_file() and not p.is_symlink()]
    if not exrs:
        return None
    sample_indices = sorted({0, len(exrs) // 2, len(exrs) - 1})
    max_val = -math.inf
    sampled = 0
    for idx in sample_indices:
        loaded = _read_bounded_exr_rgb(exrs[idx])
        if loaded is None:
            continue
        raw_rgb, _ = loaded
        rgb = raw_rgb.astype(np.float32)
        finite = rgb[np.isfinite(rgb)]
        if finite.size > 0:
            sampled += 1
            max_val = max(max_val, float(finite.max()))
    return max_val if sampled > 0 else None


def _discover_dataset_result_dir(
    dataset_root: Path, sample: str, scale: str, sequence: str,
) -> tuple[Path, str] | None:
    sample_lower = sample.lower()
    scale_lower = scale.lower()
    preferred_names = (f"{sample_lower}_{scale_lower}", sample_lower)
    for root_name in ("result", "results"):
        result_root = dataset_root / root_name
        if not _is_confined_dir(result_root, dataset_root):
            continue
        children = [
            p for p in sorted(result_root.iterdir(), key=lambda x: x.name)
            if _is_confined_dir(p, dataset_root)
        ]

        def _pick_seq_or_flat(child_dir: Path) -> Path | None:
            seq_dir = child_dir / sequence
            if _is_confined_dir(seq_dir, dataset_root) and any(seq_dir.glob("*.exr")):
                return seq_dir.resolve()
            if sequence == "0000" and any(child_dir.glob("*.exr")):
                return child_dir.resolve()
            return None

        for target_name in preferred_names:
            for child in children:
                if child.name.lower() == target_name:
                    picked = _pick_seq_or_flat(child)
                    if picked is not None:
                        return picked, child.name
        matching = [
            (picked, child.name)
            for child in children
            if (picked := _pick_seq_or_flat(child)) is not None
        ]
        if len(matching) == 1:
            return matching[0][0], matching[0][1]
    return None


def _align_reference_frames(
    ref_dir: Path,
    target_frame_names: Sequence[str],
    *,
    sample: str,
    role: str,
) -> tuple[list[Path], dict[str, str], str]:
    ordered_ref, ext = collect_ordered_frames(ref_dir)
    if ext != ".exr":
        raise VideoError(f"Reference directory {ref_dir} must contain .exr frames")
    by_idx: dict[int, Path] = {}
    for path in ordered_ref:
        if path.stem.isdigit():
            by_idx[int(path.stem)] = path
    if not by_idx:
        raise VideoError(f"Reference directory {ref_dir} has no numeric .exr frames")
    avail_indices = sorted(by_idx)

    aligned_paths: list[Path] = []
    frame_mapping: dict[str, str] = {}
    exact_matches = 0
    even_preceding_matches = 0
    for target_name in target_frame_names:
        stem = Path(target_name).stem
        tidx = int(stem) if stem.isdigit() else None
        if tidx is not None and tidx in by_idx:
            chosen = by_idx[tidx]
            exact_matches += 1
        elif tidx is not None and sample == "nfru" and role == "ground_truth" and (tidx - 1) in by_idx:
            chosen = by_idx[tidx - 1]
            even_preceding_matches += 1
        elif tidx is not None:
            nearest_idx = min(avail_indices, key=lambda k: (abs(k - tidx), k))
            chosen = by_idx[nearest_idx]
        else:
            chosen = ordered_ref[min(len(aligned_paths), len(ordered_ref) - 1)]
        aligned_paths.append(chosen)
        frame_mapping[target_name] = chosen.name

    total = len(target_frame_names)
    if exact_matches == total:
        note = f"Exact 1:1 frame match ({total}/{total} frames)"
    elif even_preceding_matches == total:
        note = f"Preceding source even frames (2k) aligned to interpolated odd frames (2k+1) ({total} frames)"
    else:
        note = f"{exact_matches}/{total} exact frame matches (nearest available frame used for remaining)"
    return aligned_paths, frame_mapping, note


def _encode_frame_paths_to_mp4(
    ordered_files: Sequence[Path],
    input_dir: Path,
    output_path: Path,
    *,
    fps: int,
    effective_tonemap: str,
    effective_exposure: float,
    exposures: dict[int, float],
    ext: str = ".exr",
) -> dict[str, Any]:
    def decode_frames() -> Iterator[np.ndarray]:
        expected_shape = None
        for frame_path in ordered_files:
            rgb = load_frame_rgb8(
                frame_path, tonemap=effective_tonemap,
                exposure=_frame_exposure(frame_path, effective_exposure, exposures),
            )
            if expected_shape is None:
                expected_shape = rgb.shape
            elif rgb.shape != expected_shape:
                raise VideoError(
                    f"Inconsistent frame resolution in {input_dir}: {frame_path.name} is "
                    f"{rgb.shape[1]}x{rgb.shape[0]}, expected {expected_shape[1]}x{expected_shape[0]}"
                )
            yield rgb

    encode_info = _encode_frames_with_ffmpeg(decode_frames, output_path, fps)
    return {
        **encode_info,
        "input_dir": str(input_dir.expanduser().resolve()),
        "input_format": ext,
        "tonemap": effective_tonemap if ext == ".exr" else "srgb",
        "exposure": effective_exposure if ext == ".exr" else 1.0,
        "frame_exposures": {
            path.name: _frame_exposure(path, effective_exposure, exposures)
            for path in ordered_files
        } if exposures and ext == ".exr" else {},
        "frames": [p.name for p in ordered_files],
    }


def encode_directory_to_mp4(
    input_dir: Path,
    output_path: Path,
    *,
    fps: int = 30,
    tonemap: str = "auto",
    exposure: float | None = None,
    frame_exposures: dict[int, float] | None = None,
) -> dict[str, Any]:
    effective_tonemap, effective_exposure, inferred_exposures = _resolve_input_dir_tonemap_and_exposure(
        input_dir, tonemap, exposure
    )
    exposures = inferred_exposures if frame_exposures is None else frame_exposures
    if any(
        not isinstance(index, int) or isinstance(index, bool) or index < 0
        or not _is_positive_finite_float(value)
        for index, value in exposures.items()
    ):
        raise VideoError("Per-frame exposures must have non-negative integer indices and positive finite values")
    ordered_files, ext = collect_ordered_frames(input_dir)
    return _encode_frame_paths_to_mp4(
        ordered_files,
        input_dir,
        output_path,
        fps=fps,
        effective_tonemap=effective_tonemap,
        effective_exposure=effective_exposure,
        exposures=exposures,
        ext=ext,
    )


def _compose_comparison_grid(
    variant_frames: Sequence[tuple[str, Sequence[Path], str, float, dict[int, float]]],
) -> Iterator[np.ndarray]:
    if not variant_frames:
        raise VideoError("No variant frames provided for comparison grid")
    frame_count = len(variant_frames[0][1])
    if frame_count == 0:
        raise VideoError("Variant has zero frames for comparison grid")
    timeline = [path.stem for path in variant_frames[0][1]]
    if any([path.stem for path in paths] != timeline for _, paths, _, _, _ in variant_frames):
        raise VideoError("Comparison variants must have identical frame timelines; refusing to truncate")

    num_variants = len(variant_frames)
    cols = 2 if num_variants > 1 else 1
    rows = math.ceil(num_variants / cols)
    first_tonemap, first_exposure = variant_frames[0][2], variant_frames[0][3]
    tile_h, tile_w, _ = load_frame_rgb8(
        variant_frames[0][1][0], tonemap=first_tonemap,
        exposure=_frame_exposure(variant_frames[0][1][0], first_exposure, variant_frames[0][4]),
    ).shape

    for f_idx in range(frame_count):
        canvas = np.zeros((rows * tile_h, cols * tile_w, 3), dtype=np.uint8)
        for v_idx, (label, frames, v_tonemap, v_exposure, frame_exposures) in enumerate(variant_frames):
            r = v_idx // cols
            c = v_idx % cols
            tile = load_frame_rgb8(
                frames[f_idx], tonemap=v_tonemap,
                exposure=_frame_exposure(frames[f_idx], v_exposure, frame_exposures),
            )
            if tile.shape[:2] != (tile_h, tile_w):
                raise VideoError("Cannot composite variants with mismatched resolutions")
            stamped = _stamp_label(tile, label, scale=max(1, min(3, tile_w // 320)))
            canvas[r * tile_h : (r + 1) * tile_h, c * tile_w : (c + 1) * tile_w] = stamped
        yield canvas


def generate_videos_from_manifest(
    replay_manifest_path: str | Path,
    *,
    output_dir: str | Path | None = None,
    fps: int = 30,
    tonemap: str = "auto",
    exposure: float | None = None,
    comparison_grid: bool = False,
    report_paths: Sequence[Path] = (),
) -> dict[str, Any]:
    if tonemap not in (*TONEMAP_MODES, "auto"):
        raise VideoError(f"Unsupported tonemap mode {tonemap!r}; choose from {(*TONEMAP_MODES, 'auto')}")
    if exposure is not None and not _is_positive_finite_float(exposure):
        raise VideoError(f"Exposure must be finite and positive, got {exposure!r}")

    resolved_manifest = Path(replay_manifest_path).expanduser().resolve()
    if not resolved_manifest.is_file():
        raise VideoError(f"Replay manifest does not exist: {resolved_manifest}")
    try:
        manifest = json.loads(resolved_manifest.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise VideoError(f"Cannot parse replay manifest {resolved_manifest}: {error}") from error
    if not isinstance(manifest, dict):
        raise VideoError("Replay manifest must be a JSON object")

    manifest_dir = resolved_manifest.parent
    workspace = manifest_dir.parent if manifest_dir.name == "results" else manifest_dir
    videos_dir = (
        Path(output_dir).expanduser().resolve()
        if output_dir is not None
        else (workspace / "videos").resolve()
    )
    dataset_value = manifest.get("dataset")
    dataset_root: Path | None = None
    if isinstance(dataset_value, str) and dataset_value:
        dataset_root = Path(dataset_value).expanduser().resolve()
        output_paths = [
            path.expanduser().resolve()
            for path in (
                videos_dir, videos_dir / "video-manifest.json", *report_paths,
            )
        ]
        if any(path == dataset_root or dataset_root in path.parents for path in output_paths):
            raise VideoError("Video outputs must be outside the read-only source dataset")
    videos_dir.mkdir(parents=True, exist_ok=True)

    sample = str(manifest.get("sample", "nss")).lower()
    sequence = str(manifest.get("sequence", "0000"))
    raw_dataset_exp = manifest.get("dataset_exposure")
    if raw_dataset_exp is not None and not _is_positive_finite_float(raw_dataset_exp):
        raise VideoError("Replay manifest dataset_exposure must be finite and positive")
    dataset_exposure = (
        float(raw_dataset_exp)
        if _is_positive_finite_float(raw_dataset_exp)
        else _resolve_dataset_exposure(dataset_root, sequence, sample, use_config=False)
    )

    post_val_candidates = [
        workspace / "reports" / "post-validation.json",
        workspace / "reports" / "post-validation" / "post-validation.json",
    ]
    if manifest_dir.name != "results":
        post_val_candidates.extend([
            manifest_dir / "post-validation.json",
            manifest_dir / "post-validation" / "post-validation.json",
        ])
    post_val_path = next(
        (cand for cand in post_val_candidates if cand.exists() or cand.is_symlink()),
        post_val_candidates[0],
    )
    allowed_ids: set[str] | None = None
    if post_val_path.exists() or post_val_path.is_symlink():
        try:
            post_val = json.loads(post_val_path.read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
            raise VideoError(f"Cannot read post-validation report {post_val_path}: {error}") from error
        valid_variant_ids = (
            post_val.get("valid_variant_ids") if isinstance(post_val, dict) else None
        )
        if not isinstance(valid_variant_ids, list) or not all(
            isinstance(variant_id, str) and variant_id != ""
            for variant_id in valid_variant_ids
        ):
            raise VideoError(
                f"Invalid post-validation report {post_val_path}: "
                "valid_variant_ids must be an array of non-empty strings"
            )
        allowed_ids = set(valid_variant_ids)
        reported_manifest = post_val.get("replay_manifest")
        if (
            not isinstance(reported_manifest, str) or not reported_manifest
            or Path(reported_manifest).expanduser().resolve() != resolved_manifest
        ):
            raise VideoError("The post-validation report does not identify this replay manifest")
        validated_variants = post_val.get("variants")
        current_variants = manifest.get("variants")
        if (
            not isinstance(validated_variants, list)
            or not isinstance(current_variants, list)
            or any(not isinstance(variant, dict) for variant in [*validated_variants, *current_variants])
        ):
            raise VideoError("The post-validation report must identify the current replay variants")
        validated_by_id = {variant.get("variant_id"): variant for variant in validated_variants
                           if isinstance(variant.get("variant_id"), str)}
        current_by_id = {variant.get("variant_id"): variant for variant in current_variants
                         if isinstance(variant.get("variant_id"), str)}
        if (
            len(validated_by_id) != len(validated_variants)
            or len(current_by_id) != len(current_variants)
            or validated_by_id.keys() != current_by_id.keys()
            or not allowed_ids <= current_by_id.keys()
        ):
            raise VideoError("The post-validation report variants do not match this replay manifest")
        for variant_id in allowed_ids:
            validated = validated_by_id[variant_id]
            current_variant = current_by_id[variant_id]
            validated_output = validated.get("output_exr_dir")
            current_output = current_variant.get("output_exr_dir")
            if (
                validated.get("status") != "PASS" or current_variant.get("status") != "PASS"
                or not isinstance(validated_output, str) or not validated_output
                or not isinstance(current_output, str) or not current_output
            ):
                raise VideoError("A post-validation passing variant is inconsistent with this replay manifest")
            output_path = Path(current_output)
            if not output_path.is_absolute():
                output_path = manifest_dir / output_path
            if Path(validated_output).expanduser().resolve() != output_path.resolve():
                raise VideoError("A post-validation output directory does not match this replay manifest")

    variants = manifest.get("variants", [])
    if not isinstance(variants, list) or not variants:
        raise VideoError("Replay manifest contains no variants")

    video_entries: list[dict[str, Any]] = []
    skipped_variants: list[str] = []
    frames_by_variant: list[tuple[str, list[Path], str, float, dict[int, float]]] = []

    effective_input_color_space: str | None = (
        manifest.get("input_color_space")
        if isinstance(manifest.get("input_color_space"), str)
        else None
    )
    gt_dir_confined: Path | None = None
    if dataset_root is not None and dataset_root.is_dir():
        gt_candidate = dataset_root / "ground_truth" / sequence
        if _is_confined_dir(gt_candidate, dataset_root) and any(gt_candidate.glob("*.exr")):
            gt_dir_confined = gt_candidate.resolve()
    if sample == "nfru" and effective_input_color_space is None and gt_dir_confined is not None:
        try:
            gt_probe_files, _ = collect_ordered_frames(gt_dir_confined)
            effective_input_color_space = "ldr" if _is_ldr_exr_paths(gt_probe_files) else "hdr_linear"
        except VideoError:
            effective_input_color_space = None
    dataset_is_ldr = sample == "nfru" and effective_input_color_space == "ldr"

    for variant in variants:
        if not isinstance(variant, dict):
            raise VideoError("Replay manifest variants must be JSON objects")
        v_id = variant.get("variant_id")
        if not isinstance(v_id, str) or re.fullmatch(r"[A-Za-z0-9._-]+", v_id) is None:
            raise VideoError("Replay variant_id must be a non-empty filename-safe identifier")
        if variant.get("status") != "PASS" or (allowed_ids is not None and v_id not in allowed_ids):
            skipped_variants.append(v_id)
            continue

        raw_exr_dir = variant.get("output_exr_dir")
        if not isinstance(raw_exr_dir, str) or not raw_exr_dir:
            raise VideoError(f"Passing replay variant {v_id} has no output_exr_dir")
        exr_dir = Path(raw_exr_dir)
        if not exr_dir.is_absolute():
            exr_dir = (manifest_dir / exr_dir).resolve()

        v_params = variant.get("parameters") if isinstance(variant.get("parameters"), dict) else {}
        v_cfg: dict[str, Any] = {}
        raw_cfg_path = variant.get("config_path")
        if isinstance(raw_cfg_path, str) and raw_cfg_path:
            cfg_path = Path(raw_cfg_path)
            if not cfg_path.is_absolute():
                cfg_path = (manifest_dir / cfg_path).resolve()
            if cfg_path.is_file():
                try:
                    loaded_cfg = json.loads(cfg_path.read_text(encoding="utf-8"))
                    if isinstance(loaded_cfg, dict):
                        v_cfg = loaded_cfg
                except (OSError, UnicodeDecodeError, json.JSONDecodeError):
                    pass

        if _is_positive_finite_float(v_params.get("exposure")):
            variant_scene_exposure = float(v_params["exposure"])
        elif _is_positive_finite_float(v_cfg.get("Exposure")):
            variant_scene_exposure = float(v_cfg["Exposure"])
        else:
            variant_scene_exposure = dataset_exposure

        if sample == "nfru":
            if isinstance(v_params.get("tonemap"), bool):
                nfru_tonemapped = v_params["tonemap"]
            elif isinstance(v_cfg.get("Tonemap"), bool):
                nfru_tonemapped = v_cfg["Tonemap"]
            else:
                nfru_tonemapped = True
        else:
            nfru_tonemapped = False

        if tonemap == "auto":
            v_tonemap = (
                "karis"
                if sample == "nss"
                else ("none" if (nfru_tonemapped or dataset_is_ldr) else "reinhard")
            )
        else:
            v_tonemap = tonemap

        if exposure is not None:
            v_exposure = float(exposure)
        elif v_tonemap == "none":
            v_exposure = 1.0
        else:
            v_exposure = variant_scene_exposure
        override_declared = v_params.get("exposure_override")
        variant_exposure_override = (
            override_declared
            if isinstance(override_declared, bool)
            else _is_positive_finite_float(v_params.get("exposure")) or "Exposure" in v_cfg
        )
        frame_exposures = (
            _resolve_frame_exposures(dataset_root, sequence, sample, use_config=False)
            if exposure is None and v_tonemap != "none" and not variant_exposure_override
            else {}
        )
        if sample == "nfru":
            frame_exposures = {index - 1: value for index, value in frame_exposures.items() if index > 0}

        mp4_path = videos_dir / f"{v_id}.mp4"
        info = encode_directory_to_mp4(
            exr_dir,
            mp4_path,
            fps=fps,
            tonemap=v_tonemap,
            exposure=v_exposure,
            frame_exposures=frame_exposures,
        )
        video_entries.append(
            {
                "variant_id": v_id,
                "scene_exposure": variant_scene_exposure,
                **info,
            }
        )
        if comparison_grid:
            ordered_files, _ = collect_ordered_frames(exr_dir)
            frames_by_variant.append((v_id, ordered_files, v_tonemap, v_exposure, frame_exposures))

    reference_videos: list[dict[str, Any]] = []
    if video_entries and dataset_root is not None and dataset_root.is_dir():
        primary_frames: list[str] = list(video_entries[0].get("frames") or [])
        primary_width = int(video_entries[0].get("width") or 0)
        primary_height = int(video_entries[0].get("height") or 0)
        scale_str = str(manifest.get("scale") or "x2")

        ref_candidates: list[tuple[str, str, str, Path]] = []
        if gt_dir_confined is not None:
            ref_candidates.append(("__ref_ground_truth__", "Ground Truth (GT)", "ground_truth", gt_dir_confined))
        res_found = _discover_dataset_result_dir(dataset_root, sample, scale_str, sequence)
        if res_found is not None:
            res_dir, res_subdir_name = res_found
            ref_candidates.append(
                ("__ref_dataset_result__", f"Dataset Result ({res_subdir_name})", "dataset_result", res_dir)
            )

        for ref_id, ref_label, ref_role, ref_dir in ref_candidates:
            if not primary_frames:
                continue
            try:
                aligned_paths, frame_mapping, align_note = _align_reference_frames(
                    ref_dir, primary_frames, sample=sample, role=ref_role,
                )
                if sample == "nss":
                    ref_tonemap = "karis" if tonemap == "auto" else tonemap
                    ref_color_space = "linear_hdr"
                elif ref_role == "ground_truth":
                    if dataset_is_ldr:
                        ref_tonemap = "none" if tonemap == "auto" else tonemap
                        ref_color_space = "ldr"
                    else:
                        ref_tonemap = "reinhard" if tonemap == "auto" else tonemap
                        ref_color_space = "linear_hdr"
                else:
                    max_val = _exr_paths_max_value(aligned_paths)
                    if dataset_is_ldr or (max_val is not None and max_val <= 1.001):
                        ref_tonemap = "none" if tonemap == "auto" else tonemap
                        ref_color_space = "ldr" if dataset_is_ldr else "reinhard_tonemapped"
                    else:
                        ref_tonemap = "reinhard" if tonemap == "auto" else tonemap
                        ref_color_space = "linear_hdr"

                ref_exposure = (
                    float(exposure)
                    if exposure is not None
                    else (1.0 if ref_tonemap == "none" else dataset_exposure)
                )
                ref_frame_exposures = (
                    _resolve_frame_exposures(dataset_root, sequence, sample, use_config=False)
                    if exposure is None and ref_tonemap != "none"
                    else {}
                )
                if sample == "nfru" and ref_role == "dataset_result":
                    ref_frame_exposures = {
                        index - 1: value for index, value in ref_frame_exposures.items() if index > 0
                    }
                # Skip reference encoding cleanly if its resolution does not match replay output
                probe_rgb = load_frame_rgb8(aligned_paths[0], tonemap=ref_tonemap, exposure=ref_exposure)
                if primary_width > 0 and primary_height > 0 and (
                    probe_rgb.shape[1] != primary_width or probe_rgb.shape[0] != primary_height
                ):
                    continue
                ref_mp4_path = videos_dir / f"{ref_id.lstrip('_')}.mp4"
                ref_info = _encode_frame_paths_to_mp4(
                    aligned_paths,
                    ref_dir,
                    ref_mp4_path,
                    fps=fps,
                    effective_tonemap=ref_tonemap,
                    effective_exposure=ref_exposure,
                    exposures=ref_frame_exposures,
                    ext=".exr",
                )
                reference_videos.append(
                    {
                        "variant_id": ref_id,
                        "label": ref_label,
                        "role": ref_role,
                        "color_space": ref_color_space,
                        "alignment_note": align_note,
                        "frame_mapping": frame_mapping,
                        "scene_exposure": dataset_exposure,
                        **ref_info,
                    }
                )
            except (VideoError, OSError):
                continue

    comparison_video: dict[str, Any] | None = None
    if comparison_grid and len(frames_by_variant) >= 2:
        comp_path = videos_dir / "comparison.mp4"
        comparison_video = _encode_frames_with_ffmpeg(
            lambda: _compose_comparison_grid(frames_by_variant), comp_path, fps
        )

    status = "PASS" if video_entries else "FAIL"
    summary_tonemap = (
        video_entries[0]["tonemap"]
        if video_entries
        else (("karis" if sample == "nss" else "none") if tonemap == "auto" else tonemap)
    )
    summary_exposure = (
        video_entries[0]["exposure"]
        if video_entries
        else (float(exposure) if exposure is not None else (1.0 if summary_tonemap == "none" else dataset_exposure))
    )
    result_manifest: dict[str, Any] = {
        "schema_version": 1,
        "status": status,
        "replay_manifest": str(resolved_manifest),
        "output_dir": str(videos_dir),
        "fps": fps,
        "tonemap": summary_tonemap,
        "exposure": summary_exposure,
        "scene_exposure": dataset_exposure,
        "input_color_space": effective_input_color_space,
        "videos": video_entries,
        "reference_videos": reference_videos,
        "skipped_variants": skipped_variants,
        "comparison_video": comparison_video,
    }
    (videos_dir / "video-manifest.json").write_text(
        json.dumps(result_manifest, indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )
    return result_manifest
