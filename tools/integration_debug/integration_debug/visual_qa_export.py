# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

"""Export VLM-safe Visual QA diagnostics for pre-replay input and multi-variant replay."""

from __future__ import annotations

from dataclasses import dataclass
import json
import math
import os
from pathlib import Path
import re
import tempfile
from typing import Any, Sequence

import Imath
import numpy as np
import OpenEXR
from PIL import Image, ImageDraw


MAX_VLM_LONG_EDGE = 1280
MAX_IMAGE_PIXELS = 64 * 1024 * 1024
MAX_FP16 = 65504.0
DEFAULT_NFRU_EXPOSURE = math.exp(2.0)
OF_INPUT_MAX_HEIGHT = 1080
DEFAULT_ROI_SIZE = 160
DEFAULT_CELL_SIZE = 320
MAX_VISUAL_VARIANTS = 8
SCAN_MAX_WIDTH = 320
SCENE_CUT_MEDIAN_DIFF_THRESHOLD = 0.06
SCENE_CUT_RELATIVE_MULTIPLIER = 5.0
SCENE_CUT_RELATIVE_FLOOR = 0.03
MIN_ANCHOR_FRAME_GAP = 6

VARIANT_AXES = (
    "jitter_scale",
    "motion_vector_scale",
    "reverse_z",
    "flip_depth",
    "motion_vectors_jitter_cancellation",
    "transpose_view_projection",
    "tonemap",
)


class VisualQaExportError(RuntimeError):
    """Raised when required workspace metadata, lanes, or replay frames are missing."""


@dataclass(frozen=True)
class AnchorSelection:
    frame: int
    reason: str
    score: float
    roi_cx: int
    roi_cy: int


@dataclass(frozen=True)
class VariantRecord:
    variant_id: str
    parameters: dict[str, Any]
    exrs: dict[int, Path]


def _extract_frame_num(path: Path) -> int:
    matches = re.findall(r"(\d+)", path.stem)
    if not matches:
        return -1
    return int(matches[-1])


def _has_symlink_component(path: Path, root: Path) -> bool:
    try:
        rel = path.relative_to(root)
    except ValueError:
        return True
    cur = root
    if cur.is_symlink():
        return True
    for part in rel.parts:
        cur = cur / part
        if cur.is_symlink():
            return True
    return False


def _fit_grid_panel_size(
    src_w: int,
    src_h: int,
    *,
    cols: int,
    rows: int,
    max_long_edge: int = MAX_VLM_LONG_EDGE,
) -> tuple[int, int, float]:
    """Compute per-panel (w, h, scale) so a cols x rows grid fits within max_long_edge on BOTH axes."""
    safe_w = max(1, int(src_w))
    safe_h = max(1, int(src_h))
    scale = min(
        (max_long_edge / float(max(1, cols))) / float(safe_w),
        (max_long_edge / float(max(1, rows))) / float(safe_h),
        1.0,
    )
    panel_w = max(1, min(max_long_edge // max(1, cols), int(round(safe_w * scale))))
    panel_h = max(1, min(max_long_edge // max(1, rows), int(round(safe_h * scale))))
    return panel_w, panel_h, scale


def _assert_safe_output_path(out_path: Path) -> Path:
    parent = out_path.parent
    if parent.is_symlink():
        raise VisualQaExportError(f"Output directory must not be a symlink: {parent}")
    if out_path.is_symlink():
        raise VisualQaExportError(f"Refusing to overwrite symlink output path: {out_path}")
    resolved_parent = parent.resolve()
    resolved_target = (resolved_parent / out_path.name)
    if resolved_target.is_symlink():
        raise VisualQaExportError(f"Refusing to overwrite symlink output path: {resolved_target}")
    return resolved_target


def _save_image_atomic(img: Image.Image, out_path: Path) -> None:
    target = _assert_safe_output_path(out_path)
    fd, tmp_name = tempfile.mkstemp(prefix=".vqa_", suffix=target.suffix or ".png", dir=str(target.parent))
    tmp_path = Path(tmp_name)
    try:
        os.close(fd)
        img.save(tmp_path)
        os.replace(tmp_path, target)
    except Exception:
        tmp_path.unlink(missing_ok=True)
        raise


def _write_json_atomic(payload: dict[str, Any], out_path: Path) -> None:
    target = _assert_safe_output_path(out_path)
    text = json.dumps(payload, indent=2)
    fd, tmp_name = tempfile.mkstemp(prefix=".vqa_", suffix=".json", dir=str(target.parent))
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            handle.write(text)
        os.replace(tmp_path, target)
    except Exception:
        tmp_path.unlink(missing_ok=True)
        raise


def _confine_subpath(root: Path, raw_path: str | Path, *, label: str) -> Path:
    root_resolved = root.resolve()
    raw = Path(raw_path)
    candidate = raw if raw.is_absolute() else (root_resolved / raw)
    if candidate.is_symlink():
        raise VisualQaExportError(f"{label} must not be a symlink: {raw_path}")
    resolved = candidate.resolve()
    try:
        resolved.relative_to(root_resolved)
    except ValueError as exc:
        raise VisualQaExportError(f"{label} escapes confined root '{root_resolved}': {raw_path}") from exc
    if _has_symlink_component(candidate, root_resolved):
        raise VisualQaExportError(f"{label} traverses a symlink: {raw_path}")
    return resolved


def _is_positive_finite(value: Any) -> bool:
    return (
        isinstance(value, (int, float))
        and not isinstance(value, bool)
        and math.isfinite(float(value))
        and float(value) > 0.0
    )


def _index_exr_dir(directory: Path) -> dict[int, Path]:
    if directory.is_symlink() or not directory.is_dir():
        return {}
    root_resolved = directory.resolve()
    indexed: dict[int, Path] = {}
    for exr_path in sorted(directory.glob("*.exr"), key=_extract_frame_num):
        if exr_path.is_symlink() or not exr_path.is_file():
            continue
        try:
            exr_path.resolve().relative_to(root_resolved)
        except ValueError:
            continue
        fnum = _extract_frame_num(exr_path)
        if fnum >= 0:
            indexed[fnum] = exr_path
    return indexed


def _open_validated_exr(path: Path) -> tuple[Any, int, int, list[str]]:
    if path.is_symlink() or not path.is_file():
        raise VisualQaExportError(f"EXR path must be a regular non-symlink file: {path}")
    exr = OpenEXR.InputFile(str(path))
    try:
        header = exr.header()
        dw = header["dataWindow"]
        width = int(dw.max.x - dw.min.x + 1)
        height = int(dw.max.y - dw.min.y + 1)
        available = list(header["channels"].keys())
        if width <= 0 or height <= 0 or width > MAX_IMAGE_PIXELS // height:
            raise VisualQaExportError(
                f"EXR {path} dimensions {width}x{height} are invalid or exceed {MAX_IMAGE_PIXELS} pixels."
            )
        if not available:
            raise VisualQaExportError(f"EXR {path} has no image channels.")
    except Exception:
        exr.close()
        raise
    return exr, width, height, available


def read_exr_rgb(path: Path) -> np.ndarray:
    exr, width, height, available = _open_validated_exr(path)
    pt = Imath.PixelType(Imath.PixelType.FLOAT)
    try:
        def _ch(name: str) -> np.ndarray:
            return np.nan_to_num(
                np.frombuffer(exr.channel(name, pt), dtype=np.float32).reshape(height, width),
                nan=0.0,
                posinf=1.0,
                neginf=0.0,
            )

        if all(c in available for c in ("R", "G", "B")):
            return np.stack([_ch("R"), _ch("G"), _ch("B")], axis=-1)
        if len(available) >= 2:
            c0 = _ch(available[0])
            c1 = _ch(available[1])
            c2 = _ch(available[2]) if len(available) >= 3 else np.zeros_like(c0)
            return np.stack([c0, c1, c2], axis=-1)
        c0 = _ch(available[0])
        return np.stack([c0, c0, c0], axis=-1)
    finally:
        exr.close()


def read_exr_mv(path: Path) -> np.ndarray:
    exr, width, height, available = _open_validated_exr(path)
    pt = Imath.PixelType(Imath.PixelType.FLOAT)
    try:
        def _ch(name: str) -> np.ndarray:
            return np.nan_to_num(
                np.frombuffer(exr.channel(name, pt), dtype=np.float32).reshape(height, width),
                nan=0.0,
                posinf=0.0,
                neginf=0.0,
            )

        if "R" in available and "G" in available:
            u, v = _ch("R"), _ch("G")
        elif "X" in available and "Y" in available:
            u, v = _ch("X"), _ch("Y")
        else:
            u = _ch(available[0])
            v = _ch(available[min(1, len(available) - 1)])
        return np.stack([u, v], axis=-1)
    finally:
        exr.close()


def read_exr_depth(path: Path) -> np.ndarray:
    exr, width, height, available = _open_validated_exr(path)
    pt = Imath.PixelType(Imath.PixelType.FLOAT)
    try:
        ch_name = "R" if "R" in available else ("Z" if "Z" in available else available[0])
        return np.nan_to_num(
            np.frombuffer(exr.channel(ch_name, pt), dtype=np.float32).reshape(height, width),
            nan=0.0,
            posinf=0.0,
            neginf=0.0,
        )
    finally:
        exr.close()


def tonemap_srgb(
    rgb: np.ndarray,
    *,
    tonemap: str = "auto",
    exposure: float = 1.0,
) -> np.ndarray:
    exp = float(exposure) if _is_positive_finite(exposure) else 1.0
    scaled = np.nan_to_num(
        rgb.astype(np.float32) * exp,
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
        x = scaled / (1.0 + np.maximum(luma, 0.0))
    elif tonemap == "reinhard":
        x = scaled / (1.0 + scaled)
    elif tonemap == "none":
        x = np.clip(scaled, 0.0, 1.0)
    else:
        x = scaled / (1.0 + scaled) if float(np.percentile(scaled, 99.5)) > 1.5 else scaled
    x = np.clip(x, 0.0, 1.0)
    srgb = np.where(x <= 0.0031308, 12.92 * x, 1.055 * np.power(x, 1.0 / 2.4) - 0.055)
    return (np.clip(srgb, 0.0, 1.0) * 255.0).astype(np.uint8)


def _resolve_display_mode(
    resolved: dict[str, Any],
    *,
    role: str,
    frame: int,
    variant_params: dict[str, Any] | None = None,
) -> tuple[str, float]:
    """Match encoder.py / html_report.py tonemapping and exposure for source vs replay EXRs."""
    sample = resolved["sample"]
    dataset_is_ldr = resolved.get("input_color_space") == "ldr"
    frame_exposures: dict[int, float] = resolved.get("frame_exposures") or {}
    default_exp = float(resolved.get("dataset_exposure") or (DEFAULT_NFRU_EXPOSURE if sample == "nfru" else 1.0))

    vp = variant_params or {}
    override_exp = (
        float(vp["exposure"])
        if vp.get("exposure_override") is True and _is_positive_finite(vp.get("exposure"))
        else None
    )

    if sample == "nss":
        exp = override_exp if override_exp is not None else frame_exposures.get(frame, default_exp)
        return "karis", exp

    if dataset_is_ldr:
        return "none", 1.0

    if role == "replay":
        nfru_tonemapped = vp.get("tonemap") if isinstance(vp.get("tonemap"), bool) else True
        if nfru_tonemapped:
            return "none", 1.0
        src_frame = frame + 1 if frame % 2 == 1 else frame
        exp = override_exp if override_exp is not None else frame_exposures.get(src_frame, default_exp)
        return "reinhard", exp

    # NFRU linear HDR source frame: apply Reinhard with matching exposure
    exp = override_exp if override_exp is not None else frame_exposures.get(frame, default_exp)
    return "reinhard", exp


def _render_source_rgb(
    resolved: dict[str, Any],
    path: Path,
    frame: int,
    *,
    variant_params: dict[str, Any] | None = None,
) -> np.ndarray:
    tmap, exp = _resolve_display_mode(resolved, role="source", frame=frame, variant_params=variant_params)
    return tonemap_srgb(read_exr_rgb(path), tonemap=tmap, exposure=exp)


def _render_replay_rgb(
    resolved: dict[str, Any],
    path: Path,
    frame: int,
    *,
    variant_params: dict[str, Any] | None = None,
) -> np.ndarray:
    tmap, exp = _resolve_display_mode(resolved, role="replay", frame=frame, variant_params=variant_params)
    return tonemap_srgb(read_exr_rgb(path), tonemap=tmap, exposure=exp)


def _to_float_srgb(rgb_u8: np.ndarray) -> np.ndarray:
    return rgb_u8.astype(np.float32) / 255.0


def _downsample_rgb(rgb_u8: np.ndarray, max_width: int = SCAN_MAX_WIDTH) -> np.ndarray:
    h, w = rgb_u8.shape[:2]
    if w <= max_width:
        return rgb_u8
    scale = max_width / float(w)
    tw, th = max(32, int(round(w * scale))), max(32, int(round(h * scale)))
    return np.asarray(Image.fromarray(rgb_u8).resize((tw, th), Image.BILINEAR))


def _tile_peak(score_map: np.ndarray, tile_size: int = 16) -> tuple[float, float, float]:
    h, w = score_map.shape
    ts = max(4, min(tile_size, h, w))
    stride = max(2, ts // 2)
    best_val = -1.0
    best_cy, best_cx = h // 2, w // 2
    for y0 in range(0, max(1, h - ts + 1), stride):
        y1 = min(h, y0 + ts)
        for x0 in range(0, max(1, w - ts + 1), stride):
            x1 = min(w, x0 + ts)
            val = float(np.mean(score_map[y0:y1, x0:x1]))
            if val > best_val:
                best_val = val
                best_cy = (y0 + y1) // 2
                best_cx = (x0 + x1) // 2
    return best_val, best_cx / float(max(1, w)), best_cy / float(max(1, h))


def _make_diff_heatmap(a_u8: np.ndarray, b_u8: np.ndarray, gain: float = 6.0) -> np.ndarray:
    diff = np.mean(np.abs(_to_float_srgb(a_u8) - _to_float_srgb(b_u8)), axis=-1)
    v = np.clip(diff * gain, 0.0, 1.0)
    r = np.clip(v * 2.5, 0.0, 1.0)
    g = np.clip((v - 0.35) * 2.2, 0.0, 1.0)
    b = np.clip((v - 0.75) * 4.0, 0.0, 1.0)
    return (np.stack([r, g, b], axis=-1) * 255.0).astype(np.uint8)


def _visualize_mv(mv: np.ndarray) -> np.ndarray:
    u, v = mv[..., 0], mv[..., 1]
    mag = np.sqrt(u * u + v * v)
    ang = np.arctan2(v, u)
    scale = max(float(np.percentile(mag, 99.0)), 1e-4)
    norm_mag = np.clip(mag / scale, 0.0, 1.0)
    hue = (ang + np.pi) / (2.0 * np.pi)
    h6 = hue * 6.0
    i = np.floor(h6).astype(int) % 6
    f = h6 - np.floor(h6)
    p = np.zeros_like(norm_mag)
    q = norm_mag * (1.0 - f)
    t = norm_mag * f
    r = np.choose(i, [norm_mag, q, p, p, t, norm_mag])
    g = np.choose(i, [t, norm_mag, norm_mag, q, p, p])
    b = np.choose(i, [p, p, t, norm_mag, norm_mag, q])
    img = np.stack([r, g, b], axis=-1)
    img[mag < 1e-6] = [0.08, 0.08, 0.14]
    return (np.clip(img, 0.0, 1.0) * 255.0).astype(np.uint8)


def _warp_rgb_bilinear(src_u8: np.ndarray, dx_px: np.ndarray, dy_px: np.ndarray) -> np.ndarray:
    """Backward-warp src_u8 at coordinates (x + dx_px, y + dy_px) via bilinear interpolation."""
    h, w = src_u8.shape[:2]
    src = src_u8.astype(np.float32)
    yy, xx = np.meshgrid(np.arange(h, dtype=np.float32), np.arange(w, dtype=np.float32), indexing="ij")
    sx = np.clip(xx + dx_px.astype(np.float32), 0.0, float(w - 1))
    sy = np.clip(yy + dy_px.astype(np.float32), 0.0, float(h - 1))
    x0 = np.floor(sx).astype(np.int32)
    y0 = np.floor(sy).astype(np.int32)
    x1 = np.minimum(x0 + 1, w - 1)
    y1 = np.minimum(y0 + 1, h - 1)
    fx = (sx - x0)[..., None]
    fy = (sy - y0)[..., None]
    top = src[y0, x0] * (1.0 - fx) + src[y0, x1] * fx
    bot = src[y1, x0] * (1.0 - fx) + src[y1, x1] * fx
    out = top * (1.0 - fy) + bot * fy
    return np.clip(out, 0.0, 255.0).astype(np.uint8)


def _detect_adaptive_cuts(med_diffs: Sequence[tuple[int, float]], reset_frames: set[int]) -> set[int]:
    """Identify hard scene cuts via absolute threshold or 5x spike above sequence median transition."""
    cuts: set[int] = set()
    non_reset_vals = [val for fnum, val in med_diffs if fnum not in reset_frames]
    seq_med = float(np.median(non_reset_vals)) if non_reset_vals else 0.0
    rel_thresh = max(SCENE_CUT_RELATIVE_FLOOR, SCENE_CUT_RELATIVE_MULTIPLIER * seq_med)
    for fnum, val in med_diffs:
        if fnum in reset_frames or val > SCENE_CUT_MEDIAN_DIFF_THRESHOLD or val > rel_thresh:
            cuts.add(fnum)
    return cuts


def _visualize_zero_mv_change_overlay(
    cur_u8: np.ndarray,
    prev_u8: np.ndarray,
    mv: np.ndarray,
    mv_pixel_scale: tuple[float, float] | None = None,
) -> np.ndarray:
    h, w = cur_u8.shape[:2]
    mv_h, mv_w = mv.shape[:2]
    if (mv_h, mv_w) != (h, w):
        u_rs = np.asarray(Image.fromarray(mv[..., 0].astype(np.float32)).resize((w, h), Image.NEAREST))
        v_rs = np.asarray(Image.fromarray(mv[..., 1].astype(np.float32)).resize((w, h), Image.NEAREST))
    else:
        u_rs, v_rs = mv[..., 0], mv[..., 1]

    mv_mag = np.sqrt(u_rs ** 2 + v_rs ** 2)
    color_diff = np.mean(np.abs(_to_float_srgb(cur_u8) - _to_float_srgb(prev_u8)), axis=-1)
    zero_mv_suspect = (color_diff > 0.06) & (mv_mag < 1e-4)

    # Also highlight moving regions whose MV warp residual stays high despite color motion
    scale_x, scale_y = mv_pixel_scale if mv_pixel_scale is not None else (-float(w), -float(h))
    # Rescale pixel displacement if mv_pixel_scale was in render resolution vs cur_u8 resolution
    warped_prev = _warp_rgb_bilinear(prev_u8, u_rs * scale_x, v_rs * scale_y)
    warp_err = np.mean(np.abs(_to_float_srgb(cur_u8) - _to_float_srgb(warped_prev)), axis=-1)
    warp_suspect = (color_diff > 0.08) & (warp_err > 0.10) & (warp_err >= 0.85 * color_diff)

    suspect = zero_mv_suspect | warp_suspect
    signal = np.where(zero_mv_suspect, color_diff, warp_err)
    strength = np.clip((signal - 0.04) * 5.0, 0.0, 1.0) * suspect.astype(np.float32)

    base = _to_float_srgb(cur_u8) * 0.55
    overlay = base.copy()
    overlay[..., 0] = np.clip(base[..., 0] + strength * 0.95, 0.0, 1.0)
    overlay[..., 1] = np.clip(base[..., 1] * (1.0 - strength * 0.7), 0.0, 1.0)
    overlay[..., 2] = np.clip(base[..., 2] * (1.0 - strength * 0.7), 0.0, 1.0)
    return (overlay * 255.0).astype(np.uint8)


def _visualize_depth(depth: np.ndarray) -> tuple[np.ndarray, float, float]:
    dmin, dmax = float(np.min(depth)), float(np.max(depth))
    if dmax <= dmin + 1e-9:
        gray = np.zeros(depth.shape, dtype=np.uint8)
    else:
        p1, p99 = float(np.percentile(depth, 1.0)), float(np.percentile(depth, 99.0))
        lo, hi = (p1, p99) if p99 > p1 + 1e-9 else (dmin, dmax)
        norm = np.clip((depth - lo) / max(hi - lo, 1e-9), 0.0, 1.0)
        gray = (norm * 255.0).astype(np.uint8)
    return np.stack([gray, gray, gray], axis=-1), dmin, dmax


def _add_label(img: Image.Image, text: str, fg: tuple[int, int, int] = (255, 255, 100)) -> Image.Image:
    out = img.copy()
    draw = ImageDraw.Draw(out)
    box_w = min(out.width, max(120, len(text) * 7 + 14))
    draw.rectangle([0, 0, box_w, 20], fill=(0, 0, 0))
    draw.text((5, 4), text, fill=fg)
    return out


def _normalize_axis_val(val: Any) -> Any:
    if isinstance(val, list):
        return tuple(round(float(x), 4) for x in val)
    return val


def _format_axis_val(val: Any) -> str:
    if isinstance(val, (list, tuple)):
        return "[" + ",".join(f"{x:g}" for x in val) + "]"
    if isinstance(val, bool):
        return "T" if val else "F"
    return str(val)


def _short_variant_tag(record: VariantRecord, varying_axes: Sequence[str]) -> str:
    short_id = record.variant_id.split("_")[0]
    parts = [short_id]
    alias = {
        "jitter_scale": "jit",
        "motion_vector_scale": "mv",
        "reverse_z": "rz",
        "flip_depth": "fd",
        "motion_vectors_jitter_cancellation": "mvj",
        "transpose_view_projection": "vpt",
        "tonemap": "tm",
    }
    for ax in varying_axes:
        if ax in record.parameters and record.parameters[ax] is not None:
            parts.append(f"{alias.get(ax, ax)}={_format_axis_val(record.parameters[ax])}")
    return " ".join(parts)


def _resolve_workspace_inputs(
    ws_dir: Path,
    *,
    require_replay: bool = True,
    variant_id: str | None = None,
    replay_dir: Path | None = None,
) -> dict[str, Any]:
    summary_path = ws_dir / "summary.json"
    if not summary_path.is_file():
        raise VisualQaExportError(f"Missing summary.json in workspace: {ws_dir}")
    summary = json.loads(summary_path.read_text(encoding="utf-8"))

    dataset_raw = summary.get("dataset")
    if not dataset_raw:
        raise VisualQaExportError(f"summary.json missing 'dataset' field: {summary_path}")
    dataset_dir = Path(dataset_raw)
    if not dataset_dir.is_dir():
        raise VisualQaExportError(f"Source dataset directory does not exist: {dataset_dir}")

    sequence = str(summary.get("sequence") or "0000")
    sample = str(summary.get("sample") or summary.get("technique") or "nss").lower()

    spec_path = ws_dir / "reports" / "spec-check.json"
    if not spec_path.is_file():
        raise VisualQaExportError(f"Missing authoritative reports/spec-check.json: {spec_path}")
    spec = json.loads(spec_path.read_text(encoding="utf-8"))
    seq_entry = next(
        (e for e in spec.get("sequences", []) if str(e.get("sequence")) == sequence),
        spec["sequences"][0] if spec.get("sequences") else None,
    )
    if seq_entry is None:
        raise VisualQaExportError(f"No sequence entry found in {spec_path}")

    lanes: dict[str, dict[int, Path]] = {}
    for lane in seq_entry.get("lanes", []):
        lane_name = str(lane.get("name", "")).lower()
        lane_rel = lane.get("path")
        if lane_name and lane_rel:
            lane_dir = _confine_subpath(dataset_dir, lane_rel, label=f"spec-check lane '{lane_name}'")
            indexed = _index_exr_dir(lane_dir)
            if lane_name not in lanes or not lanes[lane_name]:
                lanes[lane_name] = indexed

    if not lanes.get("color"):
        raise VisualQaExportError(
            f"No source 'color' EXR frames found via spec-check.json under {dataset_dir}"
        )

    input_color_space: str | None = (
        seq_entry.get("input_color_space")
        if isinstance(seq_entry.get("input_color_space"), str)
        else None
    )

    meta_rel = seq_entry.get("metadata") or f"{sequence}.json"
    meta_path = _confine_subpath(dataset_dir, meta_rel, label="sequence metadata")
    declared_reverse_z: bool | None = None
    reset_frames: set[int] = set()
    frame_exposures: dict[int, float] = {}
    if meta_path.is_file():
        meta = json.loads(meta_path.read_text(encoding="utf-8"))
        if isinstance(meta.get("ReverseZ"), bool):
            declared_reverse_z = meta["ReverseZ"]
        for idx, frame_meta in enumerate(meta.get("Frames", meta.get("frames", []))):
            if not isinstance(frame_meta, dict):
                continue
            f_val = frame_meta.get("Frame")
            if f_val is None:
                f_val = frame_meta.get("FrameNumber")
            if f_val is None:
                f_val = idx
            f_int = int(f_val)
            if frame_meta.get("Reset"):
                reset_frames.add(f_int)
            raw_exp = frame_meta.get("Exposure")
            if _is_positive_finite(raw_exp):
                frame_exposures[f_int] = float(raw_exp)

    dataset_exposure: float = (
        next(iter(frame_exposures.values()))
        if frame_exposures
        else (DEFAULT_NFRU_EXPOSURE if sample == "nfru" else 1.0)
    )

    candidate_bases = []
    if replay_dir is not None:
        candidate_bases.extend([replay_dir, replay_dir / "results"])
    else:
        candidate_bases.extend([ws_dir / "results", ws_dir / "forced_replay" / "results"])

    variant_records: list[VariantRecord] = []
    for base in candidate_bases:
        manifest_path = base / "replay-manifest.json"
        if manifest_path.is_symlink() or not manifest_path.is_file():
            continue
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        if input_color_space is None and isinstance(manifest.get("input_color_space"), str):
            input_color_space = manifest["input_color_space"]
        if _is_positive_finite(manifest.get("dataset_exposure")):
            dataset_exposure = float(manifest["dataset_exposure"])
        raw_variants = manifest.get("variants", [])
        if variant_id:
            raw_variants = [v for v in raw_variants if v.get("variant_id") == variant_id]
        else:
            succeeded = [v for v in raw_variants if v.get("status") == "PASS" or v.get("returncode") == 0]
            raw_variants = succeeded if succeeded else raw_variants

        confined_base = base.resolve()
        for v in raw_variants:
            vid = str(v.get("variant_id", "v00"))
            if "/" in vid or "\\" in vid or vid in (".", ".."):
                raise VisualQaExportError(f"Unsafe variant_id in replay-manifest.json: {vid!r}")
            exr_dir_rel = v.get("output_exr_dir")
            out_root = _confine_subpath(
                confined_base,
                exr_dir_rel if exr_dir_rel else (Path(vid) / "output"),
                label=f"variant '{vid}' output_exr_dir",
            )
            if not out_root.is_dir() and v.get("output_dir"):
                out_root = _confine_subpath(
                    confined_base,
                    v["output_dir"],
                    label=f"variant '{vid}' output_dir",
                )
            if not out_root.is_dir():
                continue
            exrs: dict[int, Path] = {}
            for exr_path in sorted(out_root.rglob("*.exr"), key=_extract_frame_num):
                if exr_path.is_symlink() or not exr_path.is_file():
                    continue
                if _has_symlink_component(exr_path, out_root):
                    continue
                fnum = _extract_frame_num(exr_path)
                if fnum >= 0:
                    exrs[fnum] = exr_path
            if exrs:
                variant_records.append(
                    VariantRecord(
                        variant_id=vid,
                        parameters=dict(v.get("parameters") or {}),
                        exrs=exrs,
                    )
                )
        if variant_records:
            break

    if require_replay and not variant_records:
        raise VisualQaExportError(
            f"No replay output EXR frames found under {ws_dir} (checked results/ and forced_replay/results/)."
        )

    # Read optional recommended_motion_vector_scale from reports/motion-analysis.json
    recommended_mv_scale: tuple[float, float] | None = None
    motion_report_path = ws_dir / "reports" / "motion-analysis.json"
    if motion_report_path.is_file():
        try:
            mrep = json.loads(motion_report_path.read_text(encoding="utf-8"))
            for s in mrep.get("sequences", []):
                if str(s.get("sequence")) == sequence:
                    rec = (s.get("parameter_resolution") or {}).get("motion_vector_scale", {}).get("recommended_motion_vector_scale")
                    if isinstance(rec, list) and len(rec) == 2:
                        recommended_mv_scale = (float(rec[0]), float(rec[1]))
                    break
        except Exception:
            recommended_mv_scale = None

    primary_variant = variant_records[0] if variant_records else None
    return {
        "workspace_dir": ws_dir,
        "dataset_dir": dataset_dir,
        "sequence": sequence,
        "sample": sample,
        "lanes": lanes,
        "variants": variant_records,
        "primary_variant_params": primary_variant.parameters if primary_variant else {},
        "replay_exrs": primary_variant.exrs if primary_variant else {},
        "variant_id": primary_variant.variant_id if primary_variant else "input_only",
        "declared_reverse_z": declared_reverse_z,
        "reset_frames": reset_frames,
        "recommended_mv_scale": recommended_mv_scale,
        "input_color_space": input_color_space,
        "dataset_exposure": dataset_exposure,
        "frame_exposures": frame_exposures,
    }


def _scan_input_anomalies(
    resolved: dict[str, Any],
    max_anchors: int = 2,
) -> tuple[list[AnchorSelection], list[int], dict[str, Any]]:
    color_lane: dict[int, Path] = resolved["lanes"]["color"]
    mv_lane: dict[int, Path] = resolved["lanes"].get("motion", {})
    reset_frames: set[int] = resolved["reset_frames"]

    color_frames = sorted(color_lane.keys())
    first_in = read_exr_rgb(color_lane[color_frames[0]])
    in_h, in_w = first_in.shape[:2]

    stride = max(1, len(color_frames) // 48)
    scan_frames = color_frames[::stride]
    raw_entries: list[tuple[int, float, np.ndarray, np.ndarray]] = []
    med_diffs: list[tuple[int, float]] = []

    for i, fnum in enumerate(scan_frames):
        if i == 0:
            continue
        prev_idx = color_frames.index(fnum) - 1
        if prev_idx < 0:
            continue
        prev_fnum = color_frames[prev_idx]
        cur_ds = _downsample_rgb(_render_source_rgb(resolved, color_lane[fnum], fnum))
        prev_ds = _downsample_rgb(_render_source_rgb(resolved, color_lane[prev_fnum], prev_fnum))
        temporal_diff = np.mean(np.abs(_to_float_srgb(cur_ds) - _to_float_srgb(prev_ds)), axis=-1)
        med = float(np.median(temporal_diff))
        med_diffs.append((fnum, med))
        raw_entries.append((fnum, med, cur_ds, temporal_diff))

    cut_set = _detect_adaptive_cuts(med_diffs, reset_frames)
    scene_cuts = sorted(cut_set)
    zero_mv_candidates: list[AnchorSelection] = []
    motion_candidates: list[AnchorSelection] = []

    for fnum, _med, cur_ds, temporal_diff in raw_entries:
        if fnum in cut_set:
            continue

        score, ncx, ncy = _tile_peak(temporal_diff, tile_size=16)
        motion_candidates.append(
            AnchorSelection(
                frame=fnum,
                reason="input_temporal_change_peak",
                score=score,
                roi_cx=int(round(ncx * in_w)),
                roi_cy=int(round(ncy * in_h)),
            )
        )

        mv_path = mv_lane.get(fnum)
        if mv_path is not None:
            mv_arr = read_exr_mv(mv_path)
            mv_mag = np.sqrt(mv_arr[..., 0] ** 2 + mv_arr[..., 1] ** 2)
            mv_ds = np.asarray(
                Image.fromarray(mv_mag.astype(np.float32)).resize(
                    (cur_ds.shape[1], cur_ds.shape[0]), Image.NEAREST
                )
            )
            z_map = temporal_diff * (mv_ds < 1e-4).astype(np.float32)
            z_score, z_ncx, z_ncy = _tile_peak(z_map, tile_size=16)
            if z_score > 0.015:
                zero_mv_candidates.append(
                    AnchorSelection(
                        frame=fnum,
                        reason="input_zero_mv_color_change_peak",
                        score=z_score,
                        roi_cx=int(round(z_ncx * in_w)),
                        roi_cy=int(round(z_ncy * in_h)),
                    )
                )

    min_gap = min(MIN_ANCHOR_FRAME_GAP, max(2, len(color_frames) // 4))
    selected: list[AnchorSelection] = []

    def _far_enough(fnum: int) -> bool:
        return all(abs(fnum - s.frame) >= min_gap for s in selected)

    for cand in sorted(zero_mv_candidates, key=lambda c: c.score, reverse=True):
        if len(selected) >= max_anchors:
            break
        if _far_enough(cand.frame):
            selected.append(cand)
    for cand in sorted(motion_candidates, key=lambda c: c.score, reverse=True):
        if len(selected) >= max_anchors:
            break
        if _far_enough(cand.frame):
            selected.append(cand)
    if not selected:
        mid_f = color_frames[len(color_frames) // 2]
        selected.append(AnchorSelection(mid_f, "fallback_midpoint", 0.0, in_w // 2, in_h // 2))

    scan_stats = {
        "mode": "input",
        "scanned_source_frames": len(scan_frames),
        "scene_cuts_excluded": sorted(set(scene_cuts)),
        "zero_mv_candidates_count": len(zero_mv_candidates),
    }
    return selected, sorted(set(scene_cuts)), scan_stats


def _scan_replay_anomalies(
    resolved: dict[str, Any],
    max_anchors: int = 2,
) -> tuple[list[AnchorSelection], list[int], dict[str, Any]]:
    sample = resolved["sample"]
    color_lane: dict[int, Path] = resolved["lanes"]["color"]
    mv_lane: dict[int, Path] = resolved["lanes"].get("motion", {})
    replay_exrs: dict[int, Path] = resolved["replay_exrs"]
    reset_frames: set[int] = resolved["reset_frames"]

    replay_frames = sorted(replay_exrs.keys())
    first_out = read_exr_rgb(replay_exrs[replay_frames[0]])
    out_h, out_w = first_out.shape[:2]

    scene_cuts: list[int] = []
    primary_candidates: list[AnchorSelection] = []
    zero_mv_candidates: list[AnchorSelection] = []

    primary_params: dict[str, Any] = resolved.get("primary_variant_params") or {}
    if sample == "nfru":
        for fnum in replay_frames:
            if fnum % 2 == 0:
                continue
            prev_src = color_lane.get(fnum - 1)
            next_src = color_lane.get(fnum + 1)
            if prev_src is None or next_src is None:
                continue
            if fnum in reset_frames or (fnum - 1) in reset_frames or (fnum + 1) in reset_frames:
                scene_cuts.append(fnum)
                continue
            s_prev = _downsample_rgb(_render_source_rgb(resolved, prev_src, fnum - 1, variant_params=primary_params))
            s_next = _downsample_rgb(_render_source_rgb(resolved, next_src, fnum + 1, variant_params=primary_params))
            if float(np.median(np.abs(_to_float_srgb(s_next) - _to_float_srgb(s_prev)))) > SCENE_CUT_MEDIAN_DIFF_THRESHOLD:
                scene_cuts.append(fnum)
                continue
            interp_u8 = _downsample_rgb(_render_replay_rgb(resolved, replay_exrs[fnum], fnum, variant_params=primary_params))
            if interp_u8.shape != s_prev.shape:
                interp_u8 = np.asarray(
                    Image.fromarray(interp_u8).resize((s_prev.shape[1], s_prev.shape[0]), Image.BILINEAR)
                )
            mid_blend = 0.5 * (_to_float_srgb(s_prev) + _to_float_srgb(s_next))
            err_map = np.mean(np.abs(_to_float_srgb(interp_u8) - mid_blend), axis=-1)
            score, ncx, ncy = _tile_peak(err_map, tile_size=16)
            primary_candidates.append(
                AnchorSelection(fnum, "nfru_interp_deviation_peak", score, int(round(ncx * out_w)), int(round(ncy * out_h)))
            )
    else:
        stride = max(1, len(replay_frames) // 48)
        scan_frames = replay_frames[::stride]
        prev_in_ds: np.ndarray | None = None
        prev_fnum: int | None = None
        med_diffs_replay: list[tuple[int, float]] = []
        raw_replay_entries: list[tuple[int, np.ndarray, np.ndarray, np.ndarray | None]] = []

        for fnum in scan_frames:
            in_path = color_lane.get(fnum)
            if in_path is None:
                continue
            in_ds = _downsample_rgb(_render_source_rgb(resolved, in_path, fnum, variant_params=primary_params))
            out_ds = _downsample_rgb(_render_replay_rgb(resolved, replay_exrs[fnum], fnum, variant_params=primary_params))
            if out_ds.shape != in_ds.shape:
                out_ds = np.asarray(
                    Image.fromarray(out_ds).resize((in_ds.shape[1], in_ds.shape[0]), Image.BILINEAR)
                )

            step_prev_ds = None
            if prev_in_ds is not None and prev_fnum == fnum - 1:
                step_prev_ds = prev_in_ds
            elif (fnum - 1) in color_lane:
                step_prev_ds = _downsample_rgb(_render_source_rgb(resolved, color_lane[fnum - 1], fnum - 1, variant_params=primary_params))

            temporal_in_diff = None
            if step_prev_ds is not None:
                temporal_in_diff = np.mean(
                    np.abs(_to_float_srgb(in_ds) - _to_float_srgb(step_prev_ds)), axis=-1
                )
                med_diffs_replay.append((fnum, float(np.median(temporal_in_diff))))
            elif fnum in reset_frames:
                med_diffs_replay.append((fnum, 1.0))

            raw_replay_entries.append((fnum, in_ds, out_ds, temporal_in_diff))
            prev_in_ds = in_ds
            prev_fnum = fnum

        cut_set = _detect_adaptive_cuts(med_diffs_replay, reset_frames)
        scene_cuts.extend(sorted(cut_set))

        for fnum, in_ds, out_ds, temporal_in_diff in raw_replay_entries:
            if fnum in cut_set:
                continue
            out_in_err = np.mean(np.abs(_to_float_srgb(out_ds) - _to_float_srgb(in_ds)), axis=-1)
            score, ncx, ncy = _tile_peak(out_in_err, tile_size=16)
            primary_candidates.append(
                AnchorSelection(fnum, "nss_output_vs_input_peak", score, int(round(ncx * out_w)), int(round(ncy * out_h)))
            )

            mv_path = mv_lane.get(fnum)
            if temporal_in_diff is not None and mv_path is not None:
                mv_arr = read_exr_mv(mv_path)
                mv_mag = np.sqrt(mv_arr[..., 0] ** 2 + mv_arr[..., 1] ** 2)
                mv_ds = np.asarray(
                    Image.fromarray(mv_mag.astype(np.float32)).resize(
                        (in_ds.shape[1], in_ds.shape[0]), Image.NEAREST
                    )
                )
                z_map = temporal_in_diff * (mv_ds < 1e-4).astype(np.float32)
                z_score, z_ncx, z_ncy = _tile_peak(z_map, tile_size=16)
                if z_score > 0.015:
                    zero_mv_candidates.append(
                        AnchorSelection(
                            fnum, "nss_zero_mv_color_change_peak", z_score, int(round(z_ncx * out_w)), int(round(z_ncy * out_h))
                        )
                    )

    min_gap = min(MIN_ANCHOR_FRAME_GAP, max(2, len(replay_frames) // 4))
    selected: list[AnchorSelection] = []
    primary_sorted = sorted(primary_candidates, key=lambda c: c.score, reverse=True)
    zero_mv_sorted = sorted(zero_mv_candidates, key=lambda c: c.score, reverse=True)

    def _far_enough(fnum: int) -> bool:
        return all(abs(fnum - s.frame) >= min_gap for s in selected)

    if primary_sorted:
        selected.append(primary_sorted[0])
    if len(selected) < max_anchors and zero_mv_sorted:
        for cand in zero_mv_sorted:
            if _far_enough(cand.frame):
                selected.append(cand)
                break
    for cand in primary_sorted:
        if len(selected) >= max_anchors:
            break
        if _far_enough(cand.frame):
            selected.append(cand)

    if not selected:
        mid_f = replay_frames[len(replay_frames) // 2]
        selected.append(AnchorSelection(mid_f, "fallback_midpoint", 0.0, out_w // 2, out_h // 2))

    scan_stats = {
        "mode": "replay",
        "scanned_replay_frames": len(replay_frames),
        "scene_cuts_excluded": sorted(set(scene_cuts)),
        "primary_candidates_count": len(primary_candidates),
        "zero_mv_candidates_count": len(zero_mv_candidates),
    }
    return selected, sorted(set(scene_cuts)), scan_stats


def _crop_roi(rgb_u8: np.ndarray, cx: int, cy: int, roi_size: int) -> tuple[np.ndarray, tuple[int, int, int, int]]:
    h, w = rgb_u8.shape[:2]
    rs = max(32, min(roi_size, h, w))
    x0 = int(np.clip(cx - rs // 2, 0, w - rs))
    y0 = int(np.clip(cy - rs // 2, 0, h - rs))
    return rgb_u8[y0 : y0 + rs, x0 : x0 + rs], (x0, y0, x0 + rs, y0 + rs)


def _laplacian_energy(gray: np.ndarray) -> float:
    if gray.shape[0] < 3 or gray.shape[1] < 3:
        return 0.0
    lap = (
        gray[0:-2, 1:-1]
        + gray[2:, 1:-1]
        + gray[1:-1, 0:-2]
        + gray[1:-1, 2:]
        - 4.0 * gray[1:-1, 1:-1]
    )
    return float(np.mean(np.abs(lap)))


def _rank_all_variants(
    resolved: dict[str, Any],
    anchor: AnchorSelection,
) -> dict[str, Any]:
    """Score ALL N variants on 4 complementary proxy metrics and compute factorized axis marginals."""
    variants: list[VariantRecord] = resolved["variants"]
    color_lane: dict[int, Path] = resolved["lanes"]["color"]
    mv_lane: dict[int, Path] = resolved["lanes"].get("motion", {})

    fnum = anchor.frame
    is_nfru_midpoint = (
        resolved["sample"] == "nfru"
        and fnum not in color_lane
        and (fnum - 1) in color_lane
        and (fnum + 1) in color_lane
    )
    in_fnum = fnum if fnum in color_lane else min(color_lane.keys(), key=lambda k: abs(k - fnum))

    def _source_ref_for(variant_params: dict[str, Any]) -> tuple[np.ndarray, np.ndarray, np.ndarray, float]:
        if is_nfru_midpoint:
            prev_ds = _downsample_rgb(_render_source_rgb(resolved, color_lane[fnum - 1], fnum - 1, variant_params=variant_params))
            next_ds = _downsample_rgb(_render_source_rgb(resolved, color_lane[fnum + 1], fnum + 1, variant_params=variant_params))
            ref_ds = prev_ds
            ref_f = 0.5 * (_to_float_srgb(prev_ds) + _to_float_srgb(next_ds))
        else:
            ref_u8 = _render_source_rgb(resolved, color_lane[in_fnum], in_fnum, variant_params=variant_params)
            ref_ds = _downsample_rgb(ref_u8)
            ref_f = _to_float_srgb(ref_ds)
        ref_gray = np.mean(ref_f, axis=-1)
        ref_sharp = max(_laplacian_energy(ref_gray), 1e-4)
        return ref_ds, ref_f, ref_gray, ref_sharp

    in_ds, in_f, in_gray, in_sharp = _source_ref_for({})

    static_mask: np.ndarray | None = None
    if mv_lane:
        mv_fnum = fnum if fnum in mv_lane else min(mv_lane.keys(), key=lambda k: abs(k - fnum))
        mv_arr = read_exr_mv(mv_lane[mv_fnum])
        mv_mag = np.sqrt(mv_arr[..., 0] ** 2 + mv_arr[..., 1] ** 2)
        mv_ds = np.asarray(
            Image.fromarray(mv_mag.astype(np.float32)).resize(
                (in_ds.shape[1], in_ds.shape[0]), Image.NEAREST
            )
        )
        mask = mv_ds < 0.002
        if np.mean(mask) > 0.05:
            static_mask = mask

    raw_rows: list[dict[str, Any]] = []
    for rec in variants:
        v_frames = sorted(rec.exrs.keys())
        target_f = fnum if fnum in rec.exrs else min(v_frames, key=lambda k: abs(k - fnum))
        idx = v_frames.index(target_f)
        prev_f = v_frames[max(0, idx - 1)]

        if rec.parameters.get("exposure_override") is True:
            v_in_ds, v_in_f, v_in_gray, v_in_sharp = _source_ref_for(rec.parameters)
        else:
            v_in_ds, v_in_f, v_in_gray, v_in_sharp = in_ds, in_f, in_gray, in_sharp

        out_u8 = _downsample_rgb(_render_replay_rgb(resolved, rec.exrs[target_f], target_f, variant_params=rec.parameters))
        if out_u8.shape != v_in_ds.shape:
            out_u8 = np.asarray(
                Image.fromarray(out_u8).resize((v_in_ds.shape[1], v_in_ds.shape[0]), Image.BILINEAR)
            )
        prev_u8 = _downsample_rgb(_render_replay_rgb(resolved, rec.exrs[prev_f], prev_f, variant_params=rec.parameters))
        if prev_u8.shape != v_in_ds.shape:
            prev_u8 = np.asarray(
                Image.fromarray(prev_u8).resize((v_in_ds.shape[1], v_in_ds.shape[0]), Image.BILINEAR)
            )

        out_f = _to_float_srgb(out_u8)
        prev_f_arr = _to_float_srgb(prev_u8)
        err_map = np.mean(np.abs(out_f - v_in_f), axis=-1)
        out_vs_in_tile_p99 = float(np.percentile(err_map, 99.0))

        t_diff = np.mean(np.abs(out_f - prev_f_arr), axis=-1)
        static_edge_stability = (
            float(np.mean(t_diff[static_mask])) if static_mask is not None else float(np.median(t_diff))
        )

        out_gray = np.mean(out_f, axis=-1)
        sharpness_ratio = _laplacian_energy(out_gray) / v_in_sharp

        out_black = float(np.mean(out_gray < 0.02))
        in_black = float(np.mean(v_in_gray < 0.02))
        extreme_pixel_spike = max(0.0, out_black - in_black)

        blur_penalty = max(0.0, 0.85 - min(sharpness_ratio, 0.85)) * 0.25
        composite_loss = (
            0.45 * out_vs_in_tile_p99
            + 0.30 * static_edge_stability
            + 0.25 * extreme_pixel_spike
            + blur_penalty
        )

        raw_rows.append(
            {
                "variant_id": rec.variant_id,
                "parameters": rec.parameters,
                "composite_loss": round(composite_loss, 6),
                "metrics": {
                    "out_vs_in_tile_p99": round(out_vs_in_tile_p99, 6),
                    "static_edge_stability": round(static_edge_stability, 6),
                    "sharpness_ratio": round(sharpness_ratio, 4),
                    "extreme_pixel_spike": round(extreme_pixel_spike, 6),
                },
            }
        )

    ranked = sorted(raw_rows, key=lambda r: (r["composite_loss"], r["variant_id"]))
    for rank_idx, row in enumerate(ranked, start=1):
        row["rank"] = rank_idx

    varying_axes: list[str] = []
    for ax in VARIANT_AXES:
        vals = {_normalize_axis_val(r["parameters"].get(ax)) for r in ranked}
        if len(vals) > 1:
            varying_axes.append(ax)

    axis_marginals: dict[str, Any] = {}
    for ax in varying_axes:
        groups: dict[tuple[Any, ...], list[dict[str, Any]]] = {}
        for row in ranked:
            key = tuple(
                _normalize_axis_val(row["parameters"].get(other))
                for other in varying_axes
                if other != ax
            )
            groups.setdefault(key, []).append(row)

        wins: dict[str, int] = {}
        loss_sums: dict[str, list[float]] = {}
        paired_comparisons = 0
        for grp in groups.values():
            if len(grp) < 2:
                continue
            paired_comparisons += 1
            best_row = min(grp, key=lambda r: r["composite_loss"])
            best_val = _format_axis_val(best_row["parameters"].get(ax))
            wins[best_val] = wins.get(best_val, 0) + 1
            for r in grp:
                v_str = _format_axis_val(r["parameters"].get(ax))
                loss_sums.setdefault(v_str, []).append(r["composite_loss"])

        axis_marginals[ax] = {
            "paired_groups": paired_comparisons,
            "win_counts": wins,
            "mean_loss_by_value": {k: round(float(np.mean(v)), 6) for k, v in loss_sums.items()},
        }

    return {
        "anchor_frame": fnum,
        "total_variants": len(ranked),
        "varying_axes": varying_axes,
        "axis_marginals": axis_marginals,
        "ranked_variants": ranked,
    }


def _select_representative_variants(
    variants: list[VariantRecord],
    ranking: dict[str, Any],
    explicit_variants: Sequence[str] | None = None,
    max_slots: int = MAX_VISUAL_VARIANTS,
) -> list[tuple[VariantRecord, str]]:
    """Select <= max_slots variants: explicit list, all if <=8, or Baseline + Top1/2 + 1-axis ablations + Worst."""
    by_id = {v.variant_id: v for v in variants}
    rank_map = {r["variant_id"]: r["rank"] for r in ranking["ranked_variants"]}

    if explicit_variants:
        picked: list[tuple[VariantRecord, str]] = []
        for vid in explicit_variants[:max_slots]:
            if vid not in by_id:
                raise VisualQaExportError(f"Requested variant_id '{vid}' not found in replay manifest.")
            picked.append((by_id[vid], f"#{rank_map.get(vid, '?')}"))
        return picked

    if len(variants) <= max_slots:
        return [
            (by_id[r["variant_id"]], f"#{r['rank']}")
            for r in ranking["ranked_variants"]
            if r["variant_id"] in by_id
        ]

    chosen_ids: list[tuple[str, str]] = []
    seen: set[str] = set()

    def _add(vid: str, role: str) -> None:
        if len(chosen_ids) < max_slots and vid in by_id and vid not in seen:
            seen.add(vid)
            chosen_ids.append((vid, f"#{rank_map[vid]} {role}"))

    ranked_rows = ranking["ranked_variants"]
    varying_axes = ranking["varying_axes"]

    _add(variants[0].variant_id, "Base")
    if ranked_rows:
        _add(ranked_rows[0]["variant_id"], "Top1")
    if len(ranked_rows) > 1:
        _add(ranked_rows[1]["variant_id"], "Top2")

    if ranked_rows and varying_axes:
        top1_params = ranked_rows[0]["parameters"]
        ablation_budget = 4
        for ax in varying_axes:
            if ablation_budget <= 0 or len(chosen_ids) >= max_slots - 1:
                break
            for row in ranked_rows[1:]:
                diff_axes = [
                    a
                    for a in varying_axes
                    if _normalize_axis_val(row["parameters"].get(a))
                    != _normalize_axis_val(top1_params.get(a))
                ]
                if diff_axes == [ax] and row["variant_id"] not in seen:
                    _add(row["variant_id"], f"Flip:{ax[:3]}")
                    ablation_budget -= 1
                    break

    if ranked_rows:
        _add(ranked_rows[-1]["variant_id"], "Worst")

    for row in ranked_rows:
        if len(chosen_ids) >= max_slots:
            break
        _add(row["variant_id"], "Top")

    return [(by_id[vid], role) for vid, role in chosen_ids]


def _export_multi_variant_grid(
    resolved: dict[str, Any],
    selected_variants: list[tuple[VariantRecord, str]],
    ranking: dict[str, Any],
    anchor: AnchorSelection,
    out_dir: Path,
    roi_size: int = DEFAULT_ROI_SIZE,
) -> dict[str, Any]:
    """Export <= 8 variants side-by-side in a single VLM-safe <= 1280x640 ROI grid."""
    varying_axes = ranking["varying_axes"]
    n = len(selected_variants)
    cols = 2 if n <= 4 else 4
    rows = (n + cols - 1) // cols
    cell_size = min(DEFAULT_CELL_SIZE, MAX_VLM_LONG_EDGE // max(cols, rows))

    grid = Image.new("RGB", (cols * cell_size, rows * cell_size), (12, 12, 16))
    for i, (rec, role) in enumerate(selected_variants):
        v_frames = sorted(rec.exrs.keys())
        target_f = anchor.frame if anchor.frame in rec.exrs else min(v_frames, key=lambda k: abs(k - anchor.frame))
        rgb = _render_replay_rgb(resolved, rec.exrs[target_f], target_f, variant_params=rec.parameters)
        crop, _ = _crop_roi(rgb, anchor.roi_cx, anchor.roi_cy, roi_size)
        tile = Image.fromarray(crop).resize((cell_size, cell_size), Image.NEAREST)
        label = f"{role} {_short_variant_tag(rec, varying_axes)}"
        fg = (120, 255, 160) if role.startswith("#1") else (255, 235, 110)
        tile = _add_label(tile, label, fg=fg)
        grid.paste(tile, ((i % cols) * cell_size, (i // cols) * cell_size))

    out_path = out_dir / f"variants_f{anchor.frame:04d}_grid.png"
    _save_image_atomic(grid, out_path)
    return {
        "kind": "multi_variant_comparison_grid",
        "path": str(out_path),
        "width": grid.width,
        "height": grid.height,
        "frame": anchor.frame,
        "variant_ids": [rec.variant_id for rec, _ in selected_variants],
        "total_variants_ranked": ranking["total_variants"],
    }


def _export_input_only_panels(
    resolved: dict[str, Any],
    anchors: list[AnchorSelection],
    out_dir: Path,
    roi_size: int = DEFAULT_ROI_SIZE,
) -> list[dict[str, Any]]:
    color_lane: dict[int, Path] = resolved["lanes"]["color"]
    mv_lane: dict[int, Path] = resolved["lanes"].get("motion", {})
    depth_lane: dict[int, Path] = resolved["lanes"].get("depth", {})
    color_frames = sorted(color_lane.keys())

    exported: list[dict[str, Any]] = []
    for idx, anchor in enumerate(anchors, start=1):
        pos = color_frames.index(anchor.frame)
        start_pos = max(0, min(pos - 1, max(0, len(color_frames) - 4)))
        window_frames = color_frames[start_pos : start_pos + 4]

        split_2x2 = roi_size >= 256
        cell_size = min(DEFAULT_CELL_SIZE, roi_size) if split_2x2 else DEFAULT_CELL_SIZE
        tiles: list[Image.Image] = []
        for fnum in window_frames:
            rgb = _render_source_rgb(resolved, color_lane[fnum], fnum)
            crop, _ = _crop_roi(rgb, anchor.roi_cx, anchor.roi_cy, roi_size)
            tile = Image.fromarray(crop).resize((cell_size, cell_size), Image.NEAREST)
            tiles.append(_add_label(tile, f"Input f{fnum}", fg=(140, 235, 255)))

        if split_2x2:
            grid = Image.new("RGB", (cell_size * 2, cell_size * 2))
            for i, tile in enumerate(tiles[:4]):
                grid.paste(tile, ((i % 2) * cell_size, (i // 2) * cell_size))
        else:
            grid = Image.new("RGB", (cell_size * len(tiles), cell_size))
            for i, tile in enumerate(tiles):
                grid.paste(tile, (i * cell_size, 0))

        strip_path = out_dir / f"input_anchor{idx}_f{anchor.frame:04d}_filmstrip.png"
        _save_image_atomic(grid, strip_path)
        exported.append(
            {
                "kind": "input_temporal_filmstrip",
                "path": str(strip_path),
                "width": grid.width,
                "height": grid.height,
                "frames": window_frames,
            }
        )

        fnum = anchor.frame
        cur_rgb = _render_source_rgb(resolved, color_lane[fnum], fnum)
        h, w = cur_rgb.shape[:2]
        prev_f = color_frames[max(0, pos - 1)]
        prev_rgb = _render_source_rgb(resolved, color_lane[prev_f], prev_f)

        if idx == 1:
            diff_heat = _make_diff_heatmap(cur_rgb, prev_rgb, gain=6.0)
            panel_w, panel_h, scale = _fit_grid_panel_size(w, h, cols=2, rows=1)
            _, (rx0, ry0, rx1, ry1) = _crop_roi(cur_rgb, anchor.roi_cx, anchor.roi_cy, roi_size)
            cur_img = Image.fromarray(cur_rgb).resize((panel_w, panel_h), Image.BILINEAR)
            ImageDraw.Draw(cur_img).rectangle(
                [int(rx0 * scale), int(ry0 * scale), int(rx1 * scale), int(ry1 * scale)],
                outline=(0, 255, 80),
                width=2,
            )
            ctx = Image.new("RGB", (panel_w * 2, panel_h))
            ctx.paste(_add_label(cur_img, f"Source Color f{fnum} [ROI]"), (0, 0))
            ctx.paste(
                _add_label(
                    Image.fromarray(diff_heat).resize((panel_w, panel_h), Image.BILINEAR),
                    f"6x Input Temporal Diff (f{fnum} vs f{prev_f})",
                ),
                (panel_w, 0),
            )
            ctx_path = out_dir / f"input_anchor1_f{fnum:04d}_context.png"
            _save_image_atomic(ctx, ctx_path)
            exported.append(
                {
                    "kind": "input_context",
                    "path": str(ctx_path),
                    "width": ctx.width,
                    "height": ctx.height,
                    "frame": fnum,
                    "roi_box": [rx0, ry0, rx1, ry1],
                }
            )

        # Export MV/ZeroMV+WarpResidual/Depth buffer strip for EVERY selected anchor
        exported.extend(
            _export_buffer_strip(
                cur_rgb,
                prev_rgb,
                fnum,
                mv_lane,
                depth_lane,
                resolved["declared_reverse_z"],
                out_dir / f"input_anchor{idx}_f{fnum:04d}_buffers.png",
                mv_pixel_scale=resolved.get("recommended_mv_scale"),
            )
        )
    return exported


def _export_nfru_optical_flow_warp_compare(
    resolved: dict[str, Any],
    out_dir: Path,
) -> list[dict[str, Any]]:
    """Export a dedicated TP1/TM1 vs TP1/TM3 OF warp comparison PNG when older_pair_better warnings exist."""
    if resolved["sample"] != "nfru":
        return []
    color_lane: dict[int, Path] = resolved["lanes"].get("color", {})
    if not color_lane:
        return []
    ws_dir: Path | None = resolved.get("workspace_dir")
    dataset_dir: Path | None = resolved.get("dataset_dir")
    if ws_dir is None or dataset_dir is None:
        return []
    of_report_path = ws_dir / "reports" / "optical-flow-analysis.json"
    if of_report_path.is_symlink() or not of_report_path.is_file():
        return []
    try:
        of_rep = json.loads(of_report_path.read_text(encoding="utf-8"))
    except Exception:
        return []

    worst: dict[str, Any] | None = None
    worst_path_rel: str | None = None
    worst_gap = -1e9
    for f in of_rep.get("findings") or []:
        if f.get("check_id") != "optical_flow.older_pair_better":
            continue
        obs = f.get("observed") or {}
        p1 = obs.get("psnr_tm1")
        p3 = obs.get("psnr_tm3")
        if isinstance(p1, (int, float)) and isinstance(p3, (int, float)):
            gap = float(p3) - float(p1)
            if gap > worst_gap:
                worst_gap = gap
                worst = obs
                raw_path = f.get("path")
                worst_path_rel = str(raw_path) if isinstance(raw_path, str) and raw_path else None
    if worst is None:
        return []

    of_f = int(worst.get("frame", -1))
    tp1 = int(worst.get("tp1_frame", -1))
    tm1 = int(worst.get("tm1_frame", -1))
    tm3 = int(worst.get("tm3_frame", -1))
    if any(k not in color_lane for k in (tp1, tm1, tm3)):
        return []

    of_exr_path: Path | None = None
    if worst_path_rel and worst_path_rel.lower().endswith(".exr"):
        try:
            cand = _confine_subpath(dataset_dir, worst_path_rel, label="optical_flow finding path")
            if cand.is_file():
                of_exr_path = cand
        except VisualQaExportError:
            of_exr_path = None
    if of_exr_path is None:
        for lname, ldict in resolved["lanes"].items():
            if lname.startswith("optical_flow") and of_f in ldict:
                of_exr_path = ldict[of_f]
                break
    if of_exr_path is None:
        return []

    flow = read_exr_mv(of_exr_path)
    tp1_rgb = _render_source_rgb(resolved, color_lane[tp1], tp1)
    tm1_rgb = _render_source_rgb(resolved, color_lane[tm1], tm1)
    tm3_rgb = _render_source_rgb(resolved, color_lane[tm3], tm3)
    th, tw = tp1_rgb.shape[:2]

    # Downsample to 2x2 panel size so BOTH width and height are <= MAX_VLM_LONG_EDGE (1280px)
    panel_w, panel_h, _ = _fit_grid_panel_size(tw, th, cols=2, rows=2)
    tp1_p = np.asarray(Image.fromarray(tp1_rgb).resize((panel_w, panel_h), Image.BILINEAR))
    tm1_p = np.asarray(Image.fromarray(tm1_rgb).resize((panel_w, panel_h), Image.BILINEAR))
    tm3_p = np.asarray(Image.fromarray(tm3_rgb).resize((panel_w, panel_h), Image.BILINEAR))

    # Match dataset_validator/optical_flow.py units and warp convention
    units = str(worst.get("units", "of_input_pixels")).lower()
    direction = str(worst.get("direction", "forward")).lower()
    u_p = np.asarray(Image.fromarray(flow[..., 0].astype(np.float32)).resize((panel_w, panel_h), Image.BILINEAR))
    v_p = np.asarray(Image.fromarray(flow[..., 1].astype(np.float32)).resize((panel_w, panel_h), Image.BILINEAR))
    if units == "uv" or "normalized" in units:
        dx_p = u_p * float(panel_w)
        dy_p = v_p * float(panel_h)
    elif units == "of_input_pixels":
        input_h = min(th, OF_INPUT_MAX_HEIGHT)
        input_w = max(1, round(tw * input_h / float(th)))
        dx_p = u_p * (panel_w / float(input_w))
        dy_p = v_p * (panel_h / float(input_h))
    else:
        dx_p = u_p * (panel_w / float(tw))
        dy_p = v_p * (panel_h / float(th))

    psnr1 = float(worst["psnr_tm1"])
    psnr3 = float(worst["psnr_tm3"])
    quad = Image.new("RGB", (panel_w * 2, panel_h * 2))
    if direction == "forward":
        # Forward flow u(x,y) is anchored at source pixels (TM1/TM3) pointing to TP1(x+u, y+v)
        warp_tp1 = _warp_rgb_bilinear(tp1_p, dx_p, dy_p)
        diff_tm1 = _make_diff_heatmap(tm1_p, warp_tp1, gain=6.0)
        diff_tm3 = _make_diff_heatmap(tm3_p, warp_tp1, gain=6.0)
        quad.paste(_add_label(Image.fromarray(tm1_p), f"OF f{of_f} Expected Source TM1 (f{tm1})"), (0, 0))
        quad.paste(
            _add_label(Image.fromarray(warp_tp1), f"Warp TP1 (f{tp1})->Src (TM1 PSNR={psnr1:.1f}dB)", fg=(255, 160, 120)),
            (panel_w, 0),
        )
        quad.paste(
            _add_label(Image.fromarray(diff_tm1), f"6x Diff |TM1 - Warp(TP1)| Expected ({psnr1:.1f}dB)", fg=(255, 130, 130)),
            (0, panel_h),
        )
        quad.paste(
            _add_label(Image.fromarray(diff_tm3), f"6x Diff |TM3 f{tm3} - Warp(TP1)| Stale ({psnr3:.1f}dB)", fg=(140, 255, 160)),
            (panel_w, panel_h),
        )
    else:
        warp_tm1 = _warp_rgb_bilinear(tm1_p, dx_p, dy_p)
        warp_tm3 = _warp_rgb_bilinear(tm3_p, dx_p, dy_p)
        diff_tm1 = _make_diff_heatmap(tp1_p, warp_tm1, gain=6.0)
        diff_tm3 = _make_diff_heatmap(tp1_p, warp_tm3, gain=6.0)
        quad.paste(_add_label(Image.fromarray(tp1_p), f"OF f{of_f} Reference TP1 (f{tp1})"), (0, 0))
        quad.paste(
            _add_label(Image.fromarray(warp_tm1), f"Warp TM1 (f{tm1}) PSNR={psnr1:.1f}dB", fg=(255, 160, 120)),
            (panel_w, 0),
        )
        quad.paste(
            _add_label(Image.fromarray(diff_tm1), f"6x Diff |TP1 - Warp(TM1)| Expected ({psnr1:.1f}dB)", fg=(255, 130, 130)),
            (0, panel_h),
        )
        quad.paste(
            _add_label(Image.fromarray(diff_tm3), f"6x Diff |TP1 - Warp(TM3 f{tm3})| Stale ({psnr3:.1f}dB)", fg=(140, 255, 160)),
            (panel_w, panel_h),
        )
    out_path = out_dir / f"of_warp_f{of_f:04d}_compare.png"
    _save_image_atomic(quad, out_path)
    return [
        {
            "kind": "nfru_optical_flow_warp_compare",
            "path": str(out_path),
            "width": quad.width,
            "height": quad.height,
            "frame": of_f,
            "tp1_frame": tp1,
            "tm1_frame": tm1,
            "tm3_frame": tm3,
            "psnr_tm1": round(psnr1, 2),
            "psnr_tm3": round(psnr3, 2),
        }
    ]


def _export_depth_preview_grid(
    resolved: dict[str, Any],
    out_dir: Path,
) -> list[dict[str, Any]]:
    """Export up to 4 evenly sampled contrast-stretched depth frames into one 2x2 VLM-safe PNG."""
    depth_lane: dict[int, Path] = resolved["lanes"].get("depth", {})
    if not depth_lane:
        return []

    depth_frames = sorted(depth_lane.keys())
    sampled_frames: list[int] = []
    # Align with deterministic Stage 2 sampled depth preview frames when available.
    ws_dir: Path | None = resolved.get("workspace_dir")
    seq_id = str(resolved.get("sequence") or "0000")
    if isinstance(ws_dir, Path):
        depth_art_dir = ws_dir / "reports" / "artifacts" / "depth" / seq_id
        if depth_art_dir.is_dir():
            for png in sorted(depth_art_dir.glob("frame_*.png")):
                fnum = _extract_frame_num(png)
                if fnum in depth_lane and fnum not in sampled_frames:
                    sampled_frames.append(fnum)
            sampled_frames = sampled_frames[:4]
    if not sampled_frames:
        count = min(4, len(depth_frames))
        indices = np.linspace(0, len(depth_frames) - 1, count, dtype=int)
        for idx in indices:
            fnum = depth_frames[int(idx)]
            if fnum not in sampled_frames:
                sampled_frames.append(fnum)

    tiles: list[Image.Image] = []
    frame_ranges: list[dict[str, Any]] = []
    for fnum in sampled_frames:
        depth = read_exr_depth(depth_lane[fnum])
        depth_vis, dmin, dmax = _visualize_depth(depth)
        tiles.append(Image.fromarray(depth_vis))
        frame_ranges.append({"frame": fnum, "min": round(dmin, 5), "max": round(dmax, 5)})

    if not tiles:
        return []

    cols = 2 if len(tiles) >= 2 else 1
    rows = 2 if len(tiles) >= 3 else 1
    src_w, src_h = tiles[0].size
    banner_h = 28
    max_tile_w = MAX_VLM_LONG_EDGE // cols
    max_tile_h = (MAX_VLM_LONG_EDGE - banner_h) // rows
    scale = min(max_tile_w / max(src_w, 1), max_tile_h / max(src_h, 1), 1.0)
    tile_w = max(1, int(round(src_w * scale)))
    tile_h = max(1, int(round(src_h * scale)))

    grid_w = tile_w * cols
    grid_h = banner_h + tile_h * rows
    canvas = Image.new("RGB", (grid_w, grid_h), (12, 16, 22))
    draw = ImageDraw.Draw(canvas)
    decl_rz = resolved.get("declared_reverse_z")
    banner = (
        f"DEPTH 2x2 (P1..P99) | Declared ReverseZ={decl_rz} | "
        "Near BRIGHT=ReverseZ, Near DARK=StandardZ"
    )
    draw.text((8, 7), banner, fill=(125, 226, 209) if isinstance(decl_rz, bool) else (245, 194, 107))

    for i, (tile, meta) in enumerate(zip(tiles, frame_ranges)):
        resized = tile.resize((tile_w, tile_h), Image.BILINEAR)
        labeled = _add_label(
            resized,
            f"f{meta['frame']:04d} [{meta['min']:.4f}..{meta['max']:.4f}]",
            fg=(255, 255, 140),
        )
        gx = (i % cols) * tile_w
        gy = banner_h + (i // cols) * tile_h
        canvas.paste(labeled, (gx, gy))

    out_path = out_dir / "depth_2x2_grid.png"
    _save_image_atomic(canvas, out_path)
    return [
        {
            "kind": "depth_2x2_grid",
            "path": str(out_path),
            "width": canvas.width,
            "height": canvas.height,
            "frames": sampled_frames,
            "declared_reverse_z": decl_rz,
        }
    ]


def _export_buffer_strip(
    in_rgb: np.ndarray,
    prev_in_rgb: np.ndarray,
    fnum: int,
    mv_lane: dict[int, Path],
    depth_lane: dict[int, Path],
    declared_reverse_z: bool | None,
    out_path: Path,
    mv_pixel_scale: tuple[float, float] | None = None,
) -> list[dict[str, Any]]:
    out_h, out_w = in_rgb.shape[:2]
    buf_panels: list[Image.Image] = []
    panel_count = (2 if mv_lane else 0) + (1 if depth_lane else 0)
    buf_w, buf_h, _ = _fit_grid_panel_size(out_w, out_h, cols=max(1, panel_count), rows=1)

    if mv_lane:
        mv_fnum = fnum if fnum in mv_lane else min(mv_lane.keys(), key=lambda k: abs(k - fnum))
        mv_arr = read_exr_mv(mv_lane[mv_fnum])
        buf_panels.append(
            _add_label(
                Image.fromarray(_visualize_mv(mv_arr)).resize((buf_w, buf_h), Image.BILINEAR),
                f"MV HSV (dark=0) f{mv_fnum}",
            )
        )
        # Scale mv_pixel_scale proportionally if in_rgb is upscaled relative to mv_arr
        eff_scale = mv_pixel_scale
        if eff_scale is not None and mv_arr.shape[:2] != (out_h, out_w):
            eff_scale = (
                eff_scale[0] * (out_w / float(max(1, mv_arr.shape[1]))),
                eff_scale[1] * (out_h / float(max(1, mv_arr.shape[0]))),
            )
        z_overlay = _visualize_zero_mv_change_overlay(in_rgb, prev_in_rgb, mv_arr, mv_pixel_scale=eff_scale)
        buf_panels.append(
            _add_label(
                Image.fromarray(z_overlay).resize((buf_w, buf_h), Image.BILINEAR),
                f"Red=Missing/Bad MV (f{fnum})",
                fg=(255, 130, 130),
            )
        )

    if depth_lane:
        d_fnum = fnum if fnum in depth_lane else min(depth_lane.keys(), key=lambda k: abs(k - fnum))
        depth_vis, dmin, dmax = _visualize_depth(read_exr_depth(depth_lane[d_fnum]))
        buf_panels.append(
            _add_label(
                Image.fromarray(depth_vis).resize((buf_w, buf_h), Image.BILINEAR),
                f"Depth f{d_fnum} DeclRZ={declared_reverse_z} [{dmin:.3f},{dmax:.3f}]",
            )
        )

    if not buf_panels:
        return []
    strip = Image.new("RGB", (buf_w * len(buf_panels), buf_h))
    for i, bp in enumerate(buf_panels):
        strip.paste(bp, (i * buf_w, 0))
    _save_image_atomic(strip, out_path)
    return [
        {
            "kind": "buffer_diagnostics",
            "path": str(out_path),
            "width": strip.width,
            "height": strip.height,
            "frame": fnum,
        }
    ]


def _export_temporal_filmstrip(
    resolved: dict[str, Any],
    replay_exrs: dict[int, Path],
    anchor: AnchorSelection,
    out_dir: Path,
    tag: str,
    roi_size: int = DEFAULT_ROI_SIZE,
    variant_params: dict[str, Any] | None = None,
) -> list[dict[str, Any]]:
    sample = resolved["sample"]
    color_lane: dict[int, Path] = resolved["lanes"]["color"]
    replay_frames = sorted(replay_exrs.keys())

    anchor_f = anchor.frame if anchor.frame in replay_exrs else min(replay_frames, key=lambda k: abs(k - anchor.frame))
    anchor_out = _render_replay_rgb(resolved, replay_exrs[anchor_f], anchor_f, variant_params=variant_params)
    out_h, out_w = anchor_out.shape[:2]

    exported: list[dict[str, Any]] = []
    split_two_grids = roi_size >= 256
    cell_size = DEFAULT_CELL_SIZE if not split_two_grids else min(roi_size, 320)

    if sample == "nfru":
        base_even = anchor_f - 1 if anchor_f % 2 == 1 else anchor_f
        seq_steps = [
            (base_even, "Src", color_lane.get(base_even)),
            (base_even + 1, "Interp", replay_exrs.get(base_even + 1)),
            (base_even + 2, "Src", color_lane.get(base_even + 2)),
            (base_even + 3, "Interp", replay_exrs.get(base_even + 3)),
        ]
        if seq_steps[-1][2] is None and (base_even - 2) in color_lane:
            base_even -= 2
            seq_steps = [
                (base_even, "Src", color_lane.get(base_even)),
                (base_even + 1, "Interp", replay_exrs.get(base_even + 1)),
                (base_even + 2, "Src", color_lane.get(base_even + 2)),
                (base_even + 3, "Interp", replay_exrs.get(base_even + 3)),
            ]
        tiles: list[Image.Image] = []
        used_frames: list[int] = []
        for fnum, kind, path in seq_steps:
            if path is None:
                continue
            rgb = (
                _render_source_rgb(resolved, path, fnum, variant_params=variant_params)
                if kind == "Src"
                else _render_replay_rgb(resolved, path, fnum, variant_params=variant_params)
            )
            if rgb.shape[:2] != (out_h, out_w):
                rgb = np.asarray(Image.fromarray(rgb).resize((out_w, out_h), Image.BILINEAR))
            crop, _ = _crop_roi(rgb, anchor.roi_cx, anchor.roi_cy, roi_size)
            tile = Image.fromarray(crop).resize((cell_size, cell_size), Image.NEAREST)
            fg = (120, 255, 160) if kind == "Src" else (255, 220, 100)
            tiles.append(_add_label(tile, f"{kind} f{fnum}", fg=fg))
            used_frames.append(fnum)
        if not tiles:
            return exported
        strip = Image.new("RGB", (cell_size * len(tiles), cell_size))
        for i, tile in enumerate(tiles):
            strip.paste(tile, (i * cell_size, 0))
        out_path = out_dir / f"{tag}_f{anchor_f:04d}_filmstrip.png"
        _save_image_atomic(strip, out_path)
        exported.append(
            {
                "kind": "nfru_temporal_filmstrip",
                "path": str(out_path),
                "width": strip.width,
                "height": strip.height,
                "frames": used_frames,
            }
        )
        return exported

    idx = replay_frames.index(anchor_f)
    start_idx = max(0, min(idx - 1, max(0, len(replay_frames) - 4)))
    window_frames = replay_frames[start_idx : start_idx + 4]

    in_tiles: list[Image.Image] = []
    out_tiles: list[Image.Image] = []
    for fnum in window_frames:
        in_path = color_lane.get(fnum)
        if in_path is None:
            raise VisualQaExportError(
                f"Missing source color frame {fnum} in authoritative color lane for NSS filmstrip."
            )
        in_rgb = _render_source_rgb(resolved, in_path, fnum, variant_params=variant_params)
        if in_rgb.shape[:2] != (out_h, out_w):
            in_rgb = np.asarray(Image.fromarray(in_rgb).resize((out_w, out_h), Image.BILINEAR))
        out_rgb = _render_replay_rgb(resolved, replay_exrs[fnum], fnum, variant_params=variant_params)
        in_crop, _ = _crop_roi(in_rgb, anchor.roi_cx, anchor.roi_cy, roi_size)
        out_crop, _ = _crop_roi(out_rgb, anchor.roi_cx, anchor.roi_cy, roi_size)
        in_tiles.append(
            _add_label(
                Image.fromarray(in_crop).resize((cell_size, cell_size), Image.NEAREST),
                f"Input f{fnum}",
                fg=(140, 235, 255),
            )
        )
        out_tiles.append(
            _add_label(
                Image.fromarray(out_crop).resize((cell_size, cell_size), Image.NEAREST),
                f"Replay f{fnum}",
                fg=(255, 235, 110),
            )
        )

    if split_two_grids:
        for suffix, tiles, kind in (
            ("input_2x2", in_tiles, "nss_input_grid"),
            ("output_2x2", out_tiles, "nss_output_grid"),
        ):
            grid = Image.new("RGB", (cell_size * 2, cell_size * 2))
            for i, tile in enumerate(tiles[:4]):
                grid.paste(tile, ((i % 2) * cell_size, (i // 2) * cell_size))
            out_path = out_dir / f"{tag}_f{anchor_f:04d}_{suffix}.png"
            _save_image_atomic(grid, out_path)
            exported.append(
                {
                    "kind": kind,
                    "path": str(out_path),
                    "width": grid.width,
                    "height": grid.height,
                    "frames": window_frames,
                }
            )
    else:
        grid = Image.new("RGB", (cell_size * len(window_frames), cell_size * 2))
        for i, (it, ot) in enumerate(zip(in_tiles, out_tiles)):
            grid.paste(it, (i * cell_size, 0))
            grid.paste(ot, (i * cell_size, cell_size))
        out_path = out_dir / f"{tag}_f{anchor_f:04d}_filmstrip.png"
        _save_image_atomic(grid, out_path)
        exported.append(
            {
                "kind": "nss_temporal_filmstrip",
                "path": str(out_path),
                "width": grid.width,
                "height": grid.height,
                "frames": window_frames,
            }
        )
    return exported


def _export_context_and_buffers(
    resolved: dict[str, Any],
    replay_exrs: dict[int, Path],
    variant_label: str,
    anchor: AnchorSelection,
    out_dir: Path,
    roi_size: int = DEFAULT_ROI_SIZE,
    variant_params: dict[str, Any] | None = None,
) -> list[dict[str, Any]]:
    color_lane: dict[int, Path] = resolved["lanes"]["color"]
    mv_lane: dict[int, Path] = resolved["lanes"].get("motion", {})
    depth_lane: dict[int, Path] = resolved["lanes"].get("depth", {})
    replay_frames = sorted(replay_exrs.keys())

    fnum = anchor.frame if anchor.frame in replay_exrs else min(replay_frames, key=lambda k: abs(k - anchor.frame))
    out_rgb = _render_replay_rgb(resolved, replay_exrs[fnum], fnum, variant_params=variant_params)
    out_h, out_w = out_rgb.shape[:2]

    in_fnum = fnum if fnum in color_lane else min(color_lane.keys(), key=lambda k: abs(k - fnum))
    in_rgb = _render_source_rgb(resolved, color_lane[in_fnum], in_fnum, variant_params=variant_params)
    if in_rgb.shape[:2] != (out_h, out_w):
        in_rgb = np.asarray(Image.fromarray(in_rgb).resize((out_w, out_h), Image.BILINEAR))

    idx = replay_frames.index(fnum)
    prev_fnum = replay_frames[max(0, idx - 1)]
    prev_out_rgb = _render_replay_rgb(resolved, replay_exrs[prev_fnum], prev_fnum, variant_params=variant_params)

    diff_out_in = _make_diff_heatmap(out_rgb, in_rgb, gain=6.0)
    diff_temporal = _make_diff_heatmap(out_rgb, prev_out_rgb, gain=6.0)

    panel_w, panel_h, scale = _fit_grid_panel_size(out_w, out_h, cols=2, rows=2)

    _, (rx0, ry0, rx1, ry1) = _crop_roi(out_rgb, anchor.roi_cx, anchor.roi_cy, roi_size)
    out_panel_img = Image.fromarray(out_rgb).resize((panel_w, panel_h), Image.BILINEAR)
    ImageDraw.Draw(out_panel_img).rectangle(
        [int(rx0 * scale), int(ry0 * scale), int(rx1 * scale), int(ry1 * scale)],
        outline=(0, 255, 80),
        width=2,
    )

    quad = Image.new("RGB", (panel_w * 2, panel_h * 2))
    quad.paste(_add_label(Image.fromarray(in_rgb).resize((panel_w, panel_h), Image.BILINEAR), f"Source Color (f{in_fnum})"), (0, 0))
    quad.paste(_add_label(out_panel_img, f"Replay {variant_label} (f{fnum}) [ROI]"), (panel_w, 0))
    quad.paste(_add_label(Image.fromarray(diff_out_in).resize((panel_w, panel_h), Image.BILINEAR), f"6x AbsDiff (Replay vs Src f{in_fnum})"), (0, panel_h))
    quad.paste(_add_label(Image.fromarray(diff_temporal).resize((panel_w, panel_h), Image.BILINEAR), f"6x Temporal Diff (f{fnum} vs f{prev_fnum})"), (panel_w, panel_h))
    quad_path = out_dir / f"anchor1_f{fnum:04d}_context_quad.png"
    _save_image_atomic(quad, quad_path)

    smaller_keys = [k for k in color_lane.keys() if k < in_fnum]
    prev_in_fnum = max(smaller_keys) if smaller_keys else in_fnum
    prev_in_rgb = _render_source_rgb(resolved, color_lane[prev_in_fnum], prev_in_fnum, variant_params=variant_params)
    if prev_in_rgb.shape[:2] != (out_h, out_w):
        prev_in_rgb = np.asarray(Image.fromarray(prev_in_rgb).resize((out_w, out_h), Image.BILINEAR))

    exported: list[dict[str, Any]] = [
        {
            "kind": "context_quad",
            "path": str(quad_path),
            "width": quad.width,
            "height": quad.height,
            "frame": fnum,
            "roi_box": [rx0, ry0, rx1, ry1],
        }
    ]
    exported.extend(
        _export_buffer_strip(
            in_rgb,
            prev_in_rgb,
            in_fnum,
            mv_lane,
            depth_lane,
            resolved["declared_reverse_z"],
            out_dir / f"anchor1_f{fnum:04d}_buffers.png",
            mv_pixel_scale=resolved.get("recommended_mv_scale"),
        )
    )
    return exported


def export_dataset_visual_qa(
    workspace_dir: Path,
    *,
    mode: str = "auto",
    out_subdir: str = "visual_qa_frames",
    variant_id: str | None = None,
    explicit_variants: Sequence[str] | None = None,
    replay_dir: Path | None = None,
    explicit_frames: Sequence[int] | None = None,
    explicit_roi: tuple[int, int, int] | None = None,
    max_anchors: int = 2,
    roi_size: int = DEFAULT_ROI_SIZE,
) -> dict[str, Any]:
    """Export VLM-safe Visual QA PNG panels in `input`, `replay`, or `auto` mode."""
    if mode not in ("auto", "input", "replay"):
        raise VisualQaExportError(f"Unsupported mode '{mode}'; choose 'auto', 'input', or 'replay'.")

    resolved = _resolve_workspace_inputs(
        workspace_dir,
        require_replay=(mode == "replay"),
        variant_id=variant_id,
        replay_dir=replay_dir,
    )
    effective_mode = "input" if (mode == "input" or not resolved["variants"]) else "replay"

    subdir_path = Path(out_subdir)
    if subdir_path.is_absolute() or ".." in subdir_path.parts or not subdir_path.parts:
        raise VisualQaExportError(
            f"Invalid --out-subdir '{out_subdir}': must be a relative path inside the workspace."
        )
    ws_resolved = workspace_dir.resolve()
    ds_resolved = resolved["dataset_dir"].resolve()
    if ws_resolved == ds_resolved or ds_resolved in ws_resolved.parents:
        raise VisualQaExportError(
            f"Workspace '{ws_resolved}' must not be inside read-only source dataset '{ds_resolved}'."
        )
    out_dir = workspace_dir / subdir_path
    if out_dir.is_symlink():
        raise VisualQaExportError(f"Output directory must not be a symlink: {out_dir}")
    out_resolved = out_dir.resolve()
    if out_resolved == ws_resolved or ws_resolved not in out_resolved.parents:
        raise VisualQaExportError(
            f"Resolved --out-subdir '{out_resolved}' escapes workspace '{ws_resolved}'."
        )
    if out_resolved == ds_resolved or ds_resolved in out_resolved.parents:
        raise VisualQaExportError(
            f"Resolved output path '{out_resolved}' must not be inside read-only source dataset '{ds_resolved}'."
        )
    out_dir.mkdir(parents=True, exist_ok=True)

    if effective_mode == "input":
        color_lane: dict[int, Path] = resolved["lanes"]["color"]
        color_frames = sorted(color_lane.keys())
        first_in = read_exr_rgb(color_lane[color_frames[0]])
        h, w = first_in.shape[:2]
        if explicit_frames:
            anchors = []
            for req_f in explicit_frames:
                tf = req_f if req_f in color_lane else min(color_frames, key=lambda k: abs(k - req_f))
                cx, cy = (explicit_roi[0], explicit_roi[1]) if explicit_roi else (w // 2, h // 2)
                if explicit_roi:
                    roi_size = explicit_roi[2]
                anchors.append(AnchorSelection(tf, "explicit_frame_request", 0.0, cx, cy))
            scene_cuts, scan_stats = [], {"mode": "input_explicit", "requested": list(explicit_frames)}
        else:
            anchors, scene_cuts, scan_stats = _scan_input_anomalies(resolved, max_anchors=max_anchors)

        exported_images = _export_input_only_panels(resolved, anchors, out_dir, roi_size=roi_size)
        exported_images.extend(_export_depth_preview_grid(resolved, out_dir))
        exported_images.extend(_export_nfru_optical_flow_warp_compare(resolved, out_dir))
        manifest = {
            "schema_version": 1,
            "mode": "input",
            "workspace": str(workspace_dir),
            "dataset": str(resolved["dataset_dir"]),
            "sample": resolved["sample"],
            "sequence": resolved["sequence"],
            "variant_id": None,
            "total_variants": 0,
            "declared_reverse_z": resolved["declared_reverse_z"],
            "output_dimensions": {"width": w, "height": h},
            "scan_stats": scan_stats,
            "scene_cuts_excluded": scene_cuts,
            "anchors": [
                {"frame": a.frame, "reason": a.reason, "score": round(a.score, 6), "roi_center": [a.roi_cx, a.roi_cy]}
                for a in anchors
            ],
            "variant_ranking_file": None,
            "variant_ranking": None,
            "exported_images": exported_images,
        }
        _write_json_atomic(manifest, out_dir / "visual-qa-manifest.json")
        return manifest

    variants: list[VariantRecord] = resolved["variants"]
    replay_exrs: dict[int, Path] = resolved["replay_exrs"]
    replay_frames = sorted(replay_exrs.keys())
    first_out = read_exr_rgb(replay_exrs[replay_frames[0]])
    out_h, out_w = first_out.shape[:2]

    if explicit_frames:
        anchors = []
        color_lane = resolved["lanes"]["color"]
        for req_f in explicit_frames:
            tf = req_f if req_f in replay_exrs else min(replay_frames, key=lambda k: abs(k - req_f))
            if explicit_roi is not None:
                cx, cy, roi_size = explicit_roi
            else:
                in_f = tf if tf in color_lane else min(color_lane.keys(), key=lambda k: abs(k - tf))
                primary_params = resolved.get("primary_variant_params") or {}
                in_ds = _downsample_rgb(_render_source_rgb(resolved, color_lane[in_f], in_f, variant_params=primary_params))
                out_ds = _downsample_rgb(_render_replay_rgb(resolved, replay_exrs[tf], tf, variant_params=primary_params))
                if out_ds.shape != in_ds.shape:
                    out_ds = np.asarray(Image.fromarray(out_ds).resize((in_ds.shape[1], in_ds.shape[0]), Image.BILINEAR))
                _, ncx, ncy = _tile_peak(np.mean(np.abs(_to_float_srgb(out_ds) - _to_float_srgb(in_ds)), axis=-1), tile_size=16)
                cx, cy = int(round(ncx * out_w)), int(round(ncy * out_h))
            anchors.append(AnchorSelection(tf, "explicit_frame_request", 0.0, cx, cy))
        scene_cuts, scan_stats = [], {"mode": "replay_explicit", "requested": list(explicit_frames)}
    else:
        anchors, scene_cuts, scan_stats = _scan_replay_anomalies(resolved, max_anchors=max_anchors)

    exported_images: list[dict[str, Any]] = []
    ranking_summary: dict[str, Any] | None = None
    featured_variant = variants[0]

    if len(variants) >= 2:
        ranking_summary = _rank_all_variants(resolved, anchors[0])
        _write_json_atomic(ranking_summary, out_dir / "variant-ranking.json")
        selected_reps = _select_representative_variants(
            variants, ranking_summary, explicit_variants=explicit_variants, max_slots=MAX_VISUAL_VARIANTS
        )
        exported_images.append(
            _export_multi_variant_grid(resolved, selected_reps, ranking_summary, anchors[0], out_dir, roi_size=roi_size)
        )
        top1_id = ranking_summary["ranked_variants"][0]["variant_id"]
        featured_variant = next((v for v in variants if v.variant_id == top1_id), variants[0])

    for idx, anchor in enumerate(anchors, start=1):
        exported_images.extend(
            _export_temporal_filmstrip(
                resolved,
                featured_variant.exrs,
                anchor,
                out_dir,
                tag=f"anchor{idx}",
                roi_size=roi_size,
                variant_params=featured_variant.parameters,
            )
        )
        if idx == 1:
            exported_images.extend(
                _export_context_and_buffers(
                    resolved,
                    featured_variant.exrs,
                    featured_variant.variant_id,
                    anchor,
                    out_dir,
                    roi_size=roi_size,
                    variant_params=featured_variant.parameters,
                )
            )
        else:
            # Export MV/ZeroMV+WarpResidual/Depth buffer strip for secondary anchors too
            color_lane = resolved["lanes"]["color"]
            fnum = anchor.frame
            in_fnum = fnum if fnum in color_lane else min(color_lane.keys(), key=lambda k: abs(k - fnum))
            in_rgb = _render_source_rgb(resolved, color_lane[in_fnum], in_fnum, variant_params=featured_variant.parameters)
            smaller_keys = [k for k in color_lane.keys() if k < in_fnum]
            prev_in_fnum = max(smaller_keys) if smaller_keys else in_fnum
            prev_in_rgb = _render_source_rgb(resolved, color_lane[prev_in_fnum], prev_in_fnum, variant_params=featured_variant.parameters)
            exported_images.extend(
                _export_buffer_strip(
                    in_rgb,
                    prev_in_rgb,
                    in_fnum,
                    resolved["lanes"].get("motion", {}),
                    resolved["lanes"].get("depth", {}),
                    resolved["declared_reverse_z"],
                    out_dir / f"anchor{idx}_f{fnum:04d}_buffers.png",
                    mv_pixel_scale=resolved.get("recommended_mv_scale"),
                )
            )
    exported_images.extend(_export_depth_preview_grid(resolved, out_dir))
    exported_images.extend(_export_nfru_optical_flow_warp_compare(resolved, out_dir))

    manifest = {
        "schema_version": 1,
        "mode": "replay",
        "workspace": str(workspace_dir),
        "dataset": str(resolved["dataset_dir"]),
        "sample": resolved["sample"],
        "sequence": resolved["sequence"],
        "variant_id": featured_variant.variant_id,
        "total_variants": len(variants),
        "declared_reverse_z": resolved["declared_reverse_z"],
        "output_dimensions": {"width": out_w, "height": out_h},
        "scan_stats": scan_stats,
        "scene_cuts_excluded": scene_cuts,
        "anchors": [
            {"frame": a.frame, "reason": a.reason, "score": round(a.score, 6), "roi_center": [a.roi_cx, a.roi_cy]}
            for a in anchors
        ],
        "variant_ranking_file": "variant-ranking.json" if ranking_summary is not None else None,
        "variant_ranking": ranking_summary,
        "exported_images": exported_images,
    }
    _write_json_atomic(manifest, out_dir / "visual-qa-manifest.json")
    return manifest


def export_workspace_or_batch(
    target_path: Path,
    *,
    mode: str = "auto",
    out_subdir: str = "visual_qa_frames",
    variant_id: str | None = None,
    explicit_variants: Sequence[str] | None = None,
    replay_dir: Path | None = None,
    explicit_frames: Sequence[int] | None = None,
    explicit_roi: tuple[int, int, int] | None = None,
    max_anchors: int = 2,
    roi_size: int = DEFAULT_ROI_SIZE,
) -> list[dict[str, Any]]:
    """Export Visual QA frames for a single dataset workspace or every child in a batch root."""
    if not target_path.is_dir():
        raise VisualQaExportError(f"Workspace path does not exist: {target_path}")

    kwargs = dict(
        mode=mode,
        out_subdir=out_subdir,
        variant_id=variant_id,
        explicit_variants=explicit_variants,
        replay_dir=replay_dir,
        explicit_frames=explicit_frames,
        explicit_roi=explicit_roi,
        max_anchors=max_anchors,
        roi_size=roi_size,
    )
    if (target_path / "reports" / "spec-check.json").is_file():
        return [export_dataset_visual_qa(target_path, **kwargs)]

    manifests: list[dict[str, Any]] = []
    for child in sorted(target_path.iterdir()):
        if child.is_dir() and (child / "reports" / "spec-check.json").is_file():
            manifests.append(export_dataset_visual_qa(child, **kwargs))
    if not manifests:
        raise VisualQaExportError(
            f"No dataset workspaces containing reports/spec-check.json found under {target_path}"
        )
    return manifests
