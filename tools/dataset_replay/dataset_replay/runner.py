# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

import itertools
import json
import math
import os
import platform
import re
import subprocess
import sys
from dataclasses import dataclass, field, replace
from pathlib import Path
from typing import Any, Callable, Sequence


SUPPORTED_SAMPLES = ("nss", "nfru")
SCALE_DIR_PATTERN = re.compile(r"^x[0-9]+(?:_[0-9]+)?$")
SEQUENCE_ID_PATTERN = re.compile(r"^[0-9]+$")
SIGN_PAIRS = ((1.0, 1.0), (1.0, -1.0), (-1.0, 1.0), (-1.0, -1.0))
# Mirrored in video generation to preserve this package's stdlib-only replay path.
DEFAULT_NFRU_EXPOSURE = math.exp(2.0)


class ReplayError(ValueError):
    pass


@dataclass(frozen=True)
class VariantSpec:
    variant_id: str
    jitter_scale: tuple[float, float] = (1.0, 1.0)
    motion_vector_scale: tuple[float, float] = (1.0, 1.0)
    reverse_z: bool | None = None
    flip_depth: bool = False
    exposure: float | None = None
    tonemap: bool | None = None
    motion_vectors_jitter_cancellation: bool | None = None
    transpose_view_projection: bool | None = None

    def to_config_dict(self) -> dict[str, Any]:
        payload: dict[str, Any] = {
            "FlipDepth": bool(self.flip_depth),
            "JitterScale": [float(self.jitter_scale[0]), float(self.jitter_scale[1])],
            "MotionVectorScale": [
                float(self.motion_vector_scale[0]),
                float(self.motion_vector_scale[1]),
            ],
        }
        if self.reverse_z is not None:
            payload["ReverseZ"] = bool(self.reverse_z)
        if self.exposure is not None:
            payload["Exposure"] = float(self.exposure)
        if self.tonemap is not None:
            payload["Tonemap"] = bool(self.tonemap)
        if self.motion_vectors_jitter_cancellation is not None:
            payload["MotionVectorsJitterCancellation"] = self.motion_vectors_jitter_cancellation
        if self.transpose_view_projection is not None:
            payload["TransposeViewProjectionOnLoad"] = self.transpose_view_projection
        return payload

    def to_manifest_parameters(
        self, default_reverse_z: bool | None = None,
        default_cancellation: bool = False, default_transpose: bool | None = None,
        default_exposure: float | None = None,
        default_tonemap: bool | None = None,
    ) -> dict[str, Any]:
        effective_reverse_z = (
            (bool(default_reverse_z) ^ self.flip_depth)
            if self.reverse_z is None
            else bool(self.reverse_z)
        )
        effective_tonemap = (
            default_tonemap if self.tonemap is None else bool(self.tonemap)
        )
        params: dict[str, Any] = {
            "jitter_scale": [float(self.jitter_scale[0]), float(self.jitter_scale[1])],
            "motion_vector_scale": [
                float(self.motion_vector_scale[0]),
                float(self.motion_vector_scale[1]),
            ],
            "reverse_z": effective_reverse_z,
            "flip_depth": bool(self.flip_depth),
            "exposure": (
                float(self.exposure)
                if self.exposure is not None
                else (float(default_exposure) if default_exposure is not None else None)
            ),
            "exposure_override": self.exposure is not None,
            "motion_vectors_jitter_cancellation": (
                default_cancellation if self.motion_vectors_jitter_cancellation is None
                else self.motion_vectors_jitter_cancellation
            ),
            "transpose_view_projection": (
                default_transpose if self.transpose_view_projection is None
                else self.transpose_view_projection
            ),
        }
        if effective_tonemap is not None:
            params["tonemap"] = effective_tonemap
        return params


@dataclass(frozen=True)
class ReplayRequest:
    dataset_path: Path
    output_dir: Path
    sample: str = "nss"
    sequence: str = "0000"
    scale: str | None = None
    frames: int | None = None
    variants: tuple[VariantSpec, ...] | None = None
    binary_path: Path | None = None
    vk_emul_layer_path: Path | None = None
    use_compute: bool | None = None
    timeout_seconds: float = 600.0
    dry_run: bool = False
    validation_report_path: Path | None = None
    dataset_config_merged: bool = False


def parse_float_pair(token: str | Sequence[ Any ], name: str = "pair") -> tuple[float, float]:
    if isinstance(token, str):
        parts = [part.strip() for part in token.split(",")]
    elif isinstance(token, Sequence):
        parts = list(token)
    else:
        raise ReplayError(f"Invalid {name} {token!r}; expected two finite numbers 'x,y'")
    if len(parts) != 2:
        raise ReplayError(f"Invalid {name} {token!r}; expected exactly two numbers 'x,y'")
    try:
        values = (float(parts[0]), float(parts[1]))
    except (TypeError, ValueError, OverflowError) as error:
        raise ReplayError(f"Invalid numeric values in {name} {token!r}") from error
    if any(isinstance(p, bool) for p in parts) or not all(math.isfinite(v) for v in values):
        raise ReplayError(f"{name} must contain two finite numbers, got {token!r}")
    return values


def parse_bool_token(token: str | bool, name: str = "boolean") -> bool:
    if isinstance(token, bool):
        return token
    normalized = str(token).strip().lower()
    if normalized in ("true", "1", "yes"):
        return True
    if normalized in ("false", "0", "no"):
        return False
    raise ReplayError(f"Invalid {name} value {token!r}; expected true or false")


def parse_positive_float(token: str | float | int, name: str = "value") -> float:
    if isinstance(token, bool):
        raise ReplayError(f"Invalid {name} {token!r}; expected a positive finite number")
    try:
        value = float(token)
    except (TypeError, ValueError, OverflowError) as error:
        raise ReplayError(f"Invalid {name} {token!r}; expected a positive finite number") from error
    if not math.isfinite(value) or value <= 0.0:
        raise ReplayError(f"{name} must be finite and greater than zero, got {token!r}")
    return value


def normalize_scale_factor(scale: str) -> tuple[str, float]:
    text = scale.strip().lower()
    if text.startswith("x"):
        numeric_part = text[1:].replace("_", ".")
    else:
        numeric_part = text.replace("_", ".")
    try:
        factor = float(numeric_part)
    except ValueError as error:
        raise ReplayError(f"Invalid scale {scale!r}; expected format like 'x2' or '1.5'") from error
    if not math.isfinite(factor) or factor < 1.0 or factor > 3.0:
        raise ReplayError(f"Scale factor must be in [1.0, 3.0], got {scale!r}")
    formatted = f"{factor:.6f}".rstrip("0").rstrip(".")
    return f"x{formatted.replace('.', '_')}", float(formatted)


def _select_scale(
    dataset_root: Path, sequence: str, requested: str | None, metadata: dict[str, Any] | None = None,
) -> str:
    if SEQUENCE_ID_PATTERN.fullmatch(sequence) is None:
        raise ReplayError(f"Sequence must be a numeric identifier such as '0000', got {sequence!r}")
    if metadata is None:
        path = dataset_root / f"{sequence}.json"
        if not path.is_file():
            raise ReplayError(f"Sequence metadata file does not exist: {path}")
        try:
            metadata = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
            raise ReplayError(f"Cannot parse sequence metadata {path}: {error}") from error
    ratios = metadata.get("UpscalingRatiosIndices") if isinstance(metadata, dict) else None
    if not isinstance(ratios, dict) or not ratios:
        raise ReplayError("Sequence metadata is missing UpscalingRatiosIndices")
    if requested is not None:
        scale_dir, _ = normalize_scale_factor(requested)
        if f"{scale_dir}_index" not in ratios:
            raise ReplayError(f"Requested scale {requested!r} is not a declared input ratio")
        return scale_dir
    if "x2_index" in ratios:
        return "x2"
    first_key = min(ratios, key=lambda key: (ratios[key], key))
    return normalize_scale_factor(first_key.removesuffix("_index"))[0]


def detect_dataset_sample(
    dataset_root: Path, scale: str = "x2", sequence: str = "0000",
) -> str:
    if not isinstance(sequence, str) or not sequence or not sequence.isdigit():
        raise ReplayError("sequence must be a numeric identifier, for example 0000")
    scale_dir, _ = normalize_scale_factor(scale)
    resolved = dataset_root.expanduser().resolve()
    if any(
        path.is_dir()
        for path in (
            resolved / scale_dir / "motion_m2" / sequence,
            resolved / scale_dir / "motion_m2",
            resolved / scale_dir / "motion_t-2" / sequence,
            resolved / scale_dir / "motion_t-2",
            resolved / "optical_flow_p2",
            resolved / "result" / f"nfru_{scale_dir}",
        )
    ):
        return "nfru"
    if (resolved / "ground_truth" / sequence).is_dir() and not any(
        (resolved / scale_dir / lane).is_dir() for lane in ("colour", "color", "motion")
    ):
        return "nfru"
    return "nss"


def _format_num_slug(value: float) -> str:
    text = f"{value:g}".replace("-", "m").replace("+", "").replace(".", "p")
    return text


def _build_variant_id(
    index: int,
    total: int,
    jitter_scale: tuple[float, float],
    mv_scale: tuple[float, float],
    flip_depth: bool,
    exposure: float | None,
    cancellation: bool | None = None,
    transpose: bool | None = None,
    reverse_z: bool | None = None,
) -> str:
    if (
        total == 1
        and jitter_scale == (1.0, 1.0)
        and mv_scale == (1.0, 1.0)
        and reverse_z is None
        and not flip_depth
        and exposure is None
        and cancellation is None
        and transpose is None
    ):
        return "baseline"

    parts = [
        f"v{index:02d}",
        f"jit_{_format_num_slug(jitter_scale[0])}_{_format_num_slug(jitter_scale[1])}",
        f"mv_{_format_num_slug(mv_scale[0])}_{_format_num_slug(mv_scale[1])}",
    ]
    if reverse_z is not None:
        parts.append(f"revz_{'true' if reverse_z else 'false'}")
    parts.append(f"flipd_{'true' if flip_depth else 'false'}")
    if exposure is not None:
        parts.append(f"exp_{_format_num_slug(exposure)}")
    if cancellation is not None:
        parts.append(f"mvjit_{str(cancellation).lower()}")
    if transpose is not None:
        parts.append(f"vpt_{str(transpose).lower()}")
    return "_".join(parts)


def load_validation_report(
    path: Path, dataset: Path, sample: str, sequence: str, scale: str,
) -> dict[str, Any]:
    resolved = path.expanduser().resolve()
    try:
        payload = json.loads(resolved.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise ReplayError(f"Cannot read validation report {resolved}: {error}") from error
    if not isinstance(payload, dict) or payload.get("status") not in ("PASS", "FAIL", "FATAL"):
        raise ReplayError("Validation report must be an input report with PASS/FAIL status")
    if payload.get("complete_scan") is not True and payload.get("replayable") is not False and payload.get("status") != "FATAL":
        raise ReplayError("Validation report does not describe a complete input scan")
    if (
        payload.get("dataset") != str(dataset.expanduser().resolve())
        or payload.get("scale") != scale
        or payload.get("profile") not in (
            ("nss-replay-v1",) if sample == "nss" else ("nfru-replay-v1", "nfru-replay-legacy")
        )
    ):
        raise ReplayError("Validation report dataset, sample/profile or scale does not match this replay")
    recommendation = payload.get("replay_recommendation")
    sequences = recommendation.get("sequences") if isinstance(recommendation, dict) else None
    if payload.get("replayable") is not False and payload.get("status") != "FATAL" and (
        not isinstance(sequences, dict) or not isinstance(sequences.get(sequence), dict)
    ):
        raise ReplayError(f"Validation report has no replay recommendation for sequence {sequence}")
    return payload


def read_dataset_config(
    dataset_root: Path,
    *,
    sample: str | None = None,
) -> tuple[dict[str, Any], Path | None]:
    """Read and validate <dataset>/config.json using stdlib only."""
    resolved_root = dataset_root.expanduser().resolve()
    candidate = resolved_root / "config.json"
    if not candidate.exists() and not candidate.is_symlink():
        return {}, None
    try:
        resolved = candidate.resolve(strict=True)
    except (OSError, RuntimeError) as error:
        raise ReplayError(f"Cannot resolve dataset config {candidate}: {error}") from error
    if resolved != resolved_root and resolved_root not in resolved.parents:
        raise ReplayError(f"Dataset config escapes the dataset root: {candidate}")
    if not resolved.is_file():
        raise ReplayError(f"Dataset config is not a regular file: {resolved}")
    try:
        raw = json.loads(resolved.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise ReplayError(f"Cannot parse dataset config {resolved}: {error}") from error
    if not isinstance(raw, dict):
        raise ReplayError(f"Dataset config {resolved} must be a JSON object")

    parsed: dict[str, Any] = {}
    for cfg_key, norm_key in (
        ("JitterScale", "jitter_scale"),
        ("MotionVectorScale", "motion_vector_scale"),
    ):
        if cfg_key in raw:
            val = raw[cfg_key]
            if not isinstance(val, list) or len(val) != 2:
                raise ReplayError(f"Dataset config {cfg_key} must be an array of two finite numbers")
            parsed[norm_key] = parse_float_pair(val, f"config.json {cfg_key}")

    bool_keys: list[tuple[str, str]] = [
        ("ReverseZ", "reverse_z"),
        ("FlipDepth", "flip_depth"),
        ("MotionVectorsJitterCancellation", "motion_vectors_jitter_cancellation"),
    ]
    if sample != "nss":
        bool_keys.extend([
            ("Tonemap", "tonemap"),
            ("TransposeViewProjectionOnLoad", "transpose_view_projection"),
        ])
    for cfg_key, norm_key in bool_keys:
        if cfg_key in raw:
            val = raw[cfg_key]
            if not isinstance(val, bool):
                raise ReplayError(f"Dataset config {cfg_key} must be a boolean")
            parsed[norm_key] = val

    if "Exposure" in raw:
        parsed["exposure"] = parse_positive_float(raw["Exposure"], "config.json Exposure")

    known_keys = {
        "JitterScale",
        "MotionVectorScale",
        "ReverseZ",
        "FlipDepth",
        "MotionVectorsJitterCancellation",
        "Exposure",
        "Tonemap",
        "TransposeViewProjectionOnLoad",
    }
    unknown_keys = sorted(str(k) for k in raw.keys() if k not in known_keys)
    if unknown_keys:
        print(
            f"WARNING: Ignoring unrecognized key(s) in {resolved}: {', '.join(unknown_keys)}. "
            "Expected PascalCase keys (e.g. Exposure, JitterScale, MotionVectorScale, ReverseZ, "
            "FlipDepth, MotionVectorsJitterCancellation, Tonemap, TransposeViewProjectionOnLoad).",
            file=sys.stderr,
        )

    return parsed, resolved


def _recommended_values(
    recommendation: dict[str, Any] | None, name: str, default: list[Any], *, optional: bool = False,
) -> list[Any]:
    if recommendation is None:
        return default
    parameters = recommendation.get("parameters")
    if optional and (not isinstance(parameters, dict) or name not in parameters):
        return default
    parameter = parameters.get(name) if isinstance(parameters, dict) else None
    if not isinstance(parameter, dict) or parameter.get("status") not in (
        "confirmed", "partially_confirmed", "inconclusive",
    ):
        raise ReplayError(f"Invalid validation resolution for {name}")
    candidates = parameter.get("candidates")
    if not isinstance(candidates, list) or not candidates:
        raise ReplayError(f"Validation resolution for {name} has no candidates")
    if parameter["status"] == "confirmed":
        if candidates != [parameter.get("value")]:
            raise ReplayError(f"Confirmed {name} must have exactly its resolved value as candidate")
    if parameter["status"] == "partially_confirmed":
        axes = parameter.get("confirmed_axes")
        if not isinstance(axes, dict) or not any(axes.get(axis) is True for axis in "xy"):
            raise ReplayError(f"Partially confirmed {name} has no confirmed axis")
        value = parse_float_pair(parameter.get("value"), name)
        for candidate in candidates:
            pair = parse_float_pair(candidate, name)
            if any(axes.get(axis) is True and pair[index] != value[index] for index, axis in enumerate("xy")):
                raise ReplayError(f"Validation candidates change a confirmed {name} axis")
    return candidates


def _has_recommendation_param(recommendation: dict[str, Any] | None, name: str) -> bool:
    if not isinstance(recommendation, dict):
        return False
    parameters = recommendation.get("parameters")
    return isinstance(parameters, dict) and isinstance(parameters.get(name), dict)


def build_variants(
    *,
    jitter_scales: Sequence[str | Sequence[Any]] | None = None,
    mv_scales: Sequence[str | Sequence[Any]] | None = None,
    reverse_z_values: Sequence[str | bool] | None = None,
    flip_depth_values: Sequence[str | bool] | None = None,
    exposures: Sequence[str | float | int] | None = None,
    tonemap_values: Sequence[str | bool] | None = None,
    mv_jitter_cancellation_values: Sequence[str | bool] | None = None,
    transpose_view_projection_values: Sequence[str | bool] | None = None,
    batch_config_path: Path | None = None,
    validation_recommendation: dict[str, Any] | None = None,
    dataset_config: dict[str, Any] | None = None,
) -> tuple[VariantSpec, ...]:
    ds_cfg = dataset_config or {}
    has_plan_jitter = _has_recommendation_param(validation_recommendation, "jitter_scale")
    has_plan_mv = _has_recommendation_param(validation_recommendation, "motion_vector_scale")
    has_plan_revz = _has_recommendation_param(validation_recommendation, "reverse_z")
    has_plan_flip = _has_recommendation_param(validation_recommendation, "flip_depth")
    has_plan_exp = _has_recommendation_param(validation_recommendation, "exposure")
    has_plan_cancel = _has_recommendation_param(validation_recommendation, "motion_vectors_jitter_cancellation")
    has_plan_vp = _has_recommendation_param(validation_recommendation, "transpose_view_projection")
    has_plan_tm = _has_recommendation_param(validation_recommendation, "tonemap")

    recommended_jitter = _recommended_values(validation_recommendation, "jitter_scale", [(1.0, 1.0)])
    recommended_mv = _recommended_values(validation_recommendation, "motion_vector_scale", [(1.0, 1.0)])
    recommended_reverse_z = _recommended_values(validation_recommendation, "reverse_z", [None], optional=True)
    recommended_flip = _recommended_values(validation_recommendation, "flip_depth", [False])
    recommended_exposure = _recommended_values(validation_recommendation, "exposure", [None], optional=True)
    recommended_cancellation = _recommended_values(validation_recommendation, "motion_vectors_jitter_cancellation", [None])
    recommended_transpose = _recommended_values(validation_recommendation, "transpose_view_projection", [None])
    recommended_tonemap = _recommended_values(validation_recommendation, "tonemap", [None], optional=True)

    # For parameters not concretely resolved/swept by variant-plan, fall back to <dataset>/config.json.
    plan_jitter_effective = has_plan_jitter and any(v is not None for v in recommended_jitter)
    plan_mv_effective = has_plan_mv and any(v is not None for v in recommended_mv)
    plan_revz_effective = has_plan_revz and any(v is not None for v in recommended_reverse_z)
    plan_flip_effective = has_plan_flip and any(v is not None for v in recommended_flip)
    plan_exp_effective = has_plan_exp and any(v is not None for v in recommended_exposure)
    plan_cancel_effective = has_plan_cancel and any(v is not None for v in recommended_cancellation)
    plan_vp_effective = has_plan_vp and any(v is not None for v in recommended_transpose)
    plan_tm_effective = has_plan_tm and any(v is not None for v in recommended_tonemap)

    if batch_config_path is not None:
        resolved = batch_config_path.expanduser().resolve()
        if not resolved.is_file():
            raise ReplayError(f"Batch config file does not exist: {resolved}")
        try:
            payload = json.loads(resolved.read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
            raise ReplayError(f"Cannot parse batch config {resolved}: {error}") from error
        entries = payload.get("variants", payload) if isinstance(payload, dict) else payload
        if not isinstance(entries, list) or not entries:
            raise ReplayError(f"Batch config must contain a non-empty list of variants: {resolved}")
        variants: list[VariantSpec] = []
        seen_ids: set[str] = set()
        for idx, item in enumerate(entries):
            if not isinstance(item, dict):
                raise ReplayError(f"Batch config entry {idx} must be a JSON object")
            if "jitter_scale" in item:
                j_scale = parse_float_pair(item["jitter_scale"], "jitter_scale")
            elif plan_jitter_effective:
                first_jitter = next(v for v in recommended_jitter if v is not None)
                j_scale = parse_float_pair(first_jitter, "jitter_scale")
            elif "jitter_scale" in ds_cfg:
                j_scale = parse_float_pair(ds_cfg["jitter_scale"], "jitter_scale")
            else:
                j_scale = (1.0, 1.0)

            if "motion_vector_scale" in item:
                m_scale = parse_float_pair(item["motion_vector_scale"], "motion_vector_scale")
            elif plan_mv_effective:
                first_mv = next(v for v in recommended_mv if v is not None)
                m_scale = parse_float_pair(first_mv, "motion_vector_scale")
            elif "motion_vector_scale" in ds_cfg:
                m_scale = parse_float_pair(ds_cfg["motion_vector_scale"], "motion_vector_scale")
            else:
                m_scale = (1.0, 1.0)

            raw_rev_z = item.get("reverse_z", item.get("ReverseZ"))
            if raw_rev_z is not None:
                rev_z: bool | None = parse_bool_token(raw_rev_z, "reverse_z")
            elif plan_revz_effective:
                rev_z = parse_bool_token(recommended_reverse_z[0], "reverse_z")
            elif "reverse_z" in ds_cfg:
                rev_z = bool(ds_cfg["reverse_z"])
            else:
                rev_z = None

            if "flip_depth" in item:
                flip_d = parse_bool_token(item["flip_depth"], "flip_depth")
            elif plan_flip_effective:
                first_flip = next(v for v in recommended_flip if v is not None)
                flip_d = parse_bool_token(first_flip, "flip_depth")
            elif "flip_depth" in ds_cfg:
                flip_d = bool(ds_cfg["flip_depth"])
            else:
                flip_d = False

            if "exposure" in item and item["exposure"] is not None:
                exp: float | None = parse_positive_float(item["exposure"], "exposure")
            elif plan_exp_effective:
                exp = parse_positive_float(recommended_exposure[0], "exposure")
            elif "exposure" in ds_cfg:
                exp = float(ds_cfg["exposure"])
            else:
                exp = None

            if "tonemap" in item and item["tonemap"] is not None:
                tmap: bool | None = parse_bool_token(item["tonemap"], "tonemap")
            elif plan_tm_effective:
                tmap = parse_bool_token(recommended_tonemap[0], "recommended tonemap")
            elif "tonemap" in ds_cfg:
                tmap = bool(ds_cfg["tonemap"])
            else:
                tmap = None

            if "motion_vectors_jitter_cancellation" in item and item["motion_vectors_jitter_cancellation"] is not None:
                cancellation: bool | None = parse_bool_token(
                    item["motion_vectors_jitter_cancellation"], "motion_vectors_jitter_cancellation"
                )
            elif plan_cancel_effective:
                cancellation = parse_bool_token(recommended_cancellation[0], "motion_vectors_jitter_cancellation")
            elif "motion_vectors_jitter_cancellation" in ds_cfg:
                cancellation = bool(ds_cfg["motion_vectors_jitter_cancellation"])
            else:
                cancellation = None

            if "transpose_view_projection" in item and item["transpose_view_projection"] is not None:
                transpose: bool | None = parse_bool_token(
                    item["transpose_view_projection"], "transpose_view_projection"
                )
            elif plan_vp_effective:
                transpose = parse_bool_token(recommended_transpose[0], "transpose_view_projection")
            elif "transpose_view_projection" in ds_cfg:
                transpose = bool(ds_cfg["transpose_view_projection"])
            else:
                transpose = None

            raw_id = item.get("variant_id")
            v_id = (
                str(raw_id).strip()
                if raw_id
                else _build_variant_id(idx, len(entries), j_scale, m_scale, flip_d, exp, cancellation, transpose, rev_z)
            )
            if not re.match(r"^[A-Za-z0-9._\-]+$", v_id):
                raise ReplayError(f"Invalid variant_id {v_id!r}; use alphanumeric, '.', '_', or '-'")
            if v_id in seen_ids:
                raise ReplayError(f"Duplicate variant_id in batch config: {v_id!r}")
            seen_ids.add(v_id)
            variants.append(
                VariantSpec(
                    variant_id=v_id,
                    jitter_scale=j_scale,
                    motion_vector_scale=m_scale,
                    reverse_z=rev_z,
                    flip_depth=flip_d,
                    exposure=exp,
                    tonemap=tmap,
                    motion_vectors_jitter_cancellation=cancellation,
                    transpose_view_projection=transpose,
                )
            )
        return tuple(variants)

    if jitter_scales:
        parsed_jitter = [parse_float_pair(token, "jitter_scale") for token in jitter_scales]
    elif jitter_scales is not None:
        parsed_jitter = list(SIGN_PAIRS)
    elif plan_jitter_effective:
        parsed_jitter = [
            parse_float_pair(pair, "recommended jitter_scale")
            for pair in recommended_jitter
            if pair is not None
        ]
    elif "jitter_scale" in ds_cfg:
        parsed_jitter = [parse_float_pair(ds_cfg["jitter_scale"], "jitter_scale")]
    else:
        parsed_jitter = [(1.0, 1.0)]

    if mv_scales:
        parsed_mv = [parse_float_pair(token, "motion_vector_scale") for token in mv_scales]
    elif mv_scales is not None:
        parsed_mv = list(SIGN_PAIRS)
    elif plan_mv_effective:
        parsed_mv = [
            parse_float_pair(pair, "recommended motion_vector_scale")
            for pair in recommended_mv
            if pair is not None
        ]
    elif "motion_vector_scale" in ds_cfg:
        parsed_mv = [parse_float_pair(ds_cfg["motion_vector_scale"], "motion_vector_scale")]
    else:
        parsed_mv = [(1.0, 1.0)]

    if reverse_z_values:
        parsed_reverse_z: list[bool | None] = [parse_bool_token(token, "reverse_z") for token in reverse_z_values]
    elif reverse_z_values is not None:
        parsed_reverse_z = [False, True]
    elif plan_revz_effective:
        parsed_reverse_z = [
            parse_bool_token(value, "recommended reverse_z") if value is not None else None
            for value in recommended_reverse_z
        ]
    elif "reverse_z" in ds_cfg:
        parsed_reverse_z = [bool(ds_cfg["reverse_z"])]
    else:
        parsed_reverse_z = [None]

    if flip_depth_values:
        parsed_flip_d = [parse_bool_token(token, "flip_depth") for token in flip_depth_values]
    elif flip_depth_values is not None:
        parsed_flip_d = [False, True]
    elif plan_flip_effective:
        parsed_flip_d = [
            parse_bool_token(value, "recommended flip_depth")
            for value in recommended_flip
            if value is not None
        ]
    elif "flip_depth" in ds_cfg:
        parsed_flip_d = [bool(ds_cfg["flip_depth"])]
    else:
        parsed_flip_d = [False]

    if exposures:
        parsed_exp: list[float | None] = [parse_positive_float(token, "exposure") for token in exposures]
    elif plan_exp_effective:
        parsed_exp = [
            parse_positive_float(value, "recommended exposure") if value is not None else None
            for value in recommended_exposure
        ]
    elif "exposure" in ds_cfg:
        parsed_exp = [float(ds_cfg["exposure"])]
    else:
        parsed_exp = [None]

    if tonemap_values:
        parsed_tonemap: list[bool | None] = [parse_bool_token(token, "tonemap") for token in tonemap_values]
    elif plan_tm_effective:
        parsed_tonemap = [
            parse_bool_token(value, "recommended tonemap") if value is not None else None
            for value in recommended_tonemap
        ]
    elif "tonemap" in ds_cfg:
        parsed_tonemap = [bool(ds_cfg["tonemap"])]
    else:
        parsed_tonemap = [None]

    if mv_jitter_cancellation_values:
        parsed_cancellation: list[bool | None] = [
            parse_bool_token(value, "motion_vectors_jitter_cancellation")
            for value in mv_jitter_cancellation_values
        ]
    elif mv_jitter_cancellation_values is not None:
        parsed_cancellation = [False, True]
    elif plan_cancel_effective:
        parsed_cancellation = [
            parse_bool_token(value, "recommended cancellation") if value is not None else None
            for value in recommended_cancellation
        ]
    elif "motion_vectors_jitter_cancellation" in ds_cfg:
        parsed_cancellation = [bool(ds_cfg["motion_vectors_jitter_cancellation"])]
    else:
        parsed_cancellation = [None]

    if transpose_view_projection_values:
        parsed_transpose: list[bool | None] = [
            parse_bool_token(value, "transpose_view_projection")
            for value in transpose_view_projection_values
        ]
    elif transpose_view_projection_values is not None:
        parsed_transpose = [False, True]
    elif plan_vp_effective:
        parsed_transpose = [
            parse_bool_token(value, "recommended transpose") if value is not None else None
            for value in recommended_transpose
        ]
    elif "transpose_view_projection" in ds_cfg:
        parsed_transpose = [bool(ds_cfg["transpose_view_projection"])]
    else:
        parsed_transpose = [None]

    combinations = list(
        itertools.product(
            parsed_jitter,
            parsed_mv,
            parsed_reverse_z,
            parsed_flip_d,
            parsed_exp,
            parsed_tonemap,
            parsed_cancellation,
            parsed_transpose,
        )
    )
    total = len(combinations)
    variants = []
    for idx, (j_scale, m_scale, rev_z, flip_d, exp, tmap, cancellation, transpose) in enumerate(combinations):
        v_id = (
            "v00_resolved_baseline" if total == 1 and validation_recommendation is not None
            else _build_variant_id(idx, total, j_scale, m_scale, flip_d, exp, cancellation, transpose, rev_z)
        )
        variants.append(
            VariantSpec(
                variant_id=v_id,
                jitter_scale=j_scale,
                motion_vector_scale=m_scale,
                reverse_z=rev_z,
                flip_depth=flip_d,
                exposure=exp,
                tonemap=tmap,
                motion_vectors_jitter_cancellation=cancellation,
                transpose_view_projection=transpose,
            )
        )
    return tuple(variants)


def discover_sample_binary(repo_root: Path, explicit_binary: Path | None = None) -> Path:
    if explicit_binary is not None:
        resolved = explicit_binary.expanduser().resolve()
        if not resolved.is_file():
            raise ReplayError(f"Sample binary does not exist: {resolved}")
        return resolved

    env_bin = os.environ.get("VULKAN_SAMPLES_BIN")
    if env_bin:
        candidate = Path(env_bin).expanduser().resolve()
        if candidate.is_file():
            return candidate

    is_windows = platform.system() == "Windows"
    exe_name = "vulkan_samples.exe" if is_windows else "vulkan_samples"
    relative_candidates = [
        f"build_linux_x64/Release/samples/app/bin/Release/x86_64/{exe_name}",
        f"build_linux_x64/Debug/samples/app/bin/Debug/x86_64/{exe_name}",
        f"build/samples/app/bin/release/AMD64/{exe_name}",
        f"build/samples/app/bin/debug/AMD64/{exe_name}",
        f"build_windows_x64/Release/samples/app/bin/release/AMD64/{exe_name}",
        f"build_windows_x64/Debug/samples/app/bin/debug/AMD64/{exe_name}",
        f"build_x64/Release/samples/app/bin/Release/x86_64/{exe_name}",
        f"build_x64/Debug/samples/app/bin/Debug/x86_64/{exe_name}",
        f"build/Release/samples/app/bin/Release/x86_64/{exe_name}",
        f"build/Debug/samples/app/bin/Debug/x86_64/{exe_name}",
        f"build/Release/samples/app/bin/release/AMD64/{exe_name}",
        f"build/Debug/samples/app/bin/debug/AMD64/{exe_name}",
        f"build_x64/Release/samples/app/bin/release/AMD64/{exe_name}",
        f"build_x64/Debug/samples/app/bin/debug/AMD64/{exe_name}",
    ]
    for rel in relative_candidates:
        candidate = (repo_root / rel).resolve()
        if candidate.is_file():
            return candidate

    raise ReplayError(
        "Could not locate vulkan_samples binary. Build samples with "
        "'python build.py -t Release -b vk_linux_x64 --build-samples' or pass --binary <path>. "
        "For --use-compute, enable NSS_ENABLE_COMPUTE_JOB_STAGES (NSS) or "
        "FRAMEINTERPOLATION_ENABLE_COMPUTE_JOB_STAGES (NFRU) through --cmake-args; "
        "also enable OPTICALFLOW_ENABLE_COMPUTE_JOB_STAGES for NFRU compute motion hints."
    )


def _prepare_runtime_environment(
    repo_root: Path,
    vk_emul_layer_path: Path | None,
) -> dict[str, str]:
    env = os.environ.copy()
    layer_dir = vk_emul_layer_path
    if layer_dir is None:
        sys_name = platform.system()
        machine = platform.machine().lower()
        if sys_name == "Windows":
            plat_dir = "Windows_AMD64"
        elif machine in ("aarch64", "arm64"):
            plat_dir = "Linux_aarch64"
        else:
            plat_dir = "Linux_x86_64"
        default_dir = repo_root / "deps" / "emulation_layer" / plat_dir
        if default_dir.is_dir():
            layer_dir = default_dir

    if layer_dir is not None:
        resolved_layer = layer_dir.expanduser().resolve()
        if not resolved_layer.is_dir():
            raise ReplayError(f"Vulkan emulation layer directory does not exist: {resolved_layer}")
        lib_candidates = [resolved_layer, resolved_layer / "lib", resolved_layer / "bin"]
        manifest_candidates = [
            resolved_layer,
            resolved_layer / "lib",
            resolved_layer / "bin",
            resolved_layer / "share" / "vulkan" / "explicit_layer.d",
        ]
        manifest_dir = next(
            (
                cand
                for cand in manifest_candidates
                if (cand / "VkLayer_Graph.json").is_file()
                and (cand / "VkLayer_Tensor.json").is_file()
            ),
            resolved_layer,
        )
        lib_dir = next(
            (
                cand
                for cand in lib_candidates
                if any(cand.glob("*VkLayer_Graph*"))
            ),
            resolved_layer,
        )
        existing_add = env.get("VK_ADD_LAYER_PATH", "")
        env["VK_ADD_LAYER_PATH"] = (
            f"{manifest_dir}{os.pathsep}{existing_add}" if existing_add else str(manifest_dir)
        )
        if not env.get("VK_INSTANCE_LAYERS"):
            env["VK_INSTANCE_LAYERS"] = os.pathsep.join(
                ("VK_LAYER_ML_Graph_Emulation", "VK_LAYER_ML_Tensor_Emulation")
            )
        if platform.system() == "Windows":
            existing_path = env.get("PATH", "")
            env["PATH"] = f"{lib_dir}{os.pathsep}{existing_path}" if existing_path else str(lib_dir)
        else:
            existing_ld = env.get("LD_LIBRARY_PATH", "")
            env["LD_LIBRARY_PATH"] = (
                f"{lib_dir}{os.pathsep}{existing_ld}" if existing_ld else str(lib_dir)
            )
    return env


def verify_replay_log(
    log_path: Path,
    sample: str,
    exit_code: int,
    output_exr_dir: Path,
    expected_saved_frames: int,
    *,
    expected_context_flags: dict[str, bool] | None = None,
) -> tuple[bool, list[str], int]:
    reasons: list[str] = []
    if exit_code != 0:
        reasons.append(f"Process exited with non-zero code {exit_code}")

    if not log_path.is_file():
        reasons.append(f"Runtime log file was not created: {log_path}")
        log_text = ""
    else:
        log_text = log_path.read_text(encoding="utf-8", errors="replace")
        if not log_text.strip():
            reasons.append("Runtime log file is empty")

    if log_text:
        context_lines = [
            line for line in log_text.splitlines() if f"{sample.upper()} context:" in line
        ]
        for name, value in (expected_context_flags or {}).items():
            if not any(f"{name}={str(value).lower()}" in line for line in context_lines):
                reasons.append(
                    f"Runtime did not confirm effective {name}={str(value).lower()}; "
                    "rebuild current samples and check explicit context flag overrides"
                )
        if sample == "nss":
            if "NSS Context created successfully" not in log_text:
                reasons.append("Missing 'NSS Context created successfully' in runtime log")
        elif sample == "nfru":
            if "NFRU FG context created successfully" not in log_text:
                reasons.append("Missing 'NFRU FG context created successfully' in runtime log")

        fatal_patterns = [
            r"Failed to create NSS context",
            r"ffx::CreateContext\(FG\) failed",
            r"Failed to load .* dataset frame",
            r"Cannot open .* dataset config",
            r"Cannot find .* dataset config",
            r"Failed to parse .* dataset config",
            r"Missing .* dataset .* directory",
            r"VK_ERROR_[A-Z0-9_]+",
            r"\[error\].*",
        ]
        for pattern in fatal_patterns:
            match = re.search(pattern, log_text, re.IGNORECASE)
            if match:
                reasons.append(f"Log error detected: {match.group(0).strip()}")
                break

    saved_exrs = (
        sorted(p for p in output_exr_dir.glob("*.exr") if p.stem.isdigit())
        if output_exr_dir.is_dir()
        else []
    )
    saved_count = len(saved_exrs)
    if saved_count != expected_saved_frames:
        reasons.append(
            f"Saved EXR frame count ({saved_count}) does not match expected ({expected_saved_frames})"
        )

    return (len(reasons) == 0), reasons, saved_count


def _contiguous_available_steps(
    dataset_root: Path,
    sample: str,
    scale_dir: str,
    sequence: str,
    max_steps: int,
) -> int:
    if max_steps <= 0:
        return max_steps
    if sample == "nss":
        color_candidates = [
            dataset_root / scale_dir / "colour" / sequence,
            dataset_root / scale_dir / "color" / sequence,
        ]
        color_dir = next((p for p in color_candidates if p.is_dir()), None)
        depth_dir = dataset_root / scale_dir / "depth" / sequence
        motion_dir = dataset_root / scale_dir / "motion" / sequence
        step_stride = 1
    else:
        color_dir = dataset_root / "ground_truth" / sequence
        depth_dir = dataset_root / scale_dir / "depth" / sequence
        motion_candidates = [
            dataset_root / scale_dir / "motion_m2" / sequence,
            dataset_root / scale_dir / "motion_t-2" / sequence,
        ]
        motion_dir = next((p for p in motion_candidates if p.is_dir()), None)
        step_stride = 2

    if color_dir is None or motion_dir is None or not depth_dir.is_dir():
        return max_steps
    lane_dirs = (color_dir, depth_dir, motion_dir)
    if not all(any(d.glob("*.exr")) for d in lane_dirs):
        return max_steps

    lane_contiguous_counts: list[int] = []
    for lane_dir in lane_dirs:
        lane_steps = 0
        for step in range(max_steps):
            frame_number = step * step_stride
            name = f"{frame_number:04d}.exr"
            if (lane_dir / name).is_file():
                lane_steps += 1
            else:
                break
        if lane_steps < 2:
            return max_steps
        lane_cutoff = lane_steps * step_stride
        if any(
            p.is_file() and p.stem.isdigit() and int(p.stem) >= lane_cutoff
            for p in lane_dir.glob("*.exr")
        ):
            return max_steps
        lane_contiguous_counts.append(lane_steps)
    contiguous = min(lane_contiguous_counts)
    if contiguous < 2 or contiguous >= max_steps:
        return max_steps
    return contiguous
def _expected_saved_frame_count(
    sample: str,
    requested_frames: int,
    sequence_metadata: dict[str, Any],
) -> int:
    frames_list = sequence_metadata.get("Frames", [])
    total_meta_frames = len(frames_list) if isinstance(frames_list, list) else requested_frames
    if sample == "nss":
        return min(requested_frames, total_meta_frames)
    if not isinstance(frames_list, list) or any(
        not isinstance(frame, dict) for frame in frames_list
    ):
        raise ReplayError("NFRU sequence metadata Frames must be an array of frame objects")
    even_frames = (total_meta_frames + 1) // 2
    effective_steps = min(requested_frames, even_frames)
    has_frame_indices = bool(frames_list) and (
        "Frame" in frames_list[0] or "FrameNumber" in frames_list[0]
    )
    saved_frames = 0
    for position, frame in enumerate(frames_list):
        frame_index = frame.get("Frame", frame.get("FrameNumber")) if has_frame_indices else position
        if (
            not isinstance(frame_index, int) or isinstance(frame_index, bool)
            or ("Frame" in frame and "FrameNumber" in frame and frame["Frame"] != frame["FrameNumber"])
        ):
            raise ReplayError("NFRU sequence Frame/FrameNumber indices must be consistent integers")
        if (
            0 < frame_index < 2 * effective_steps
            and frame_index % 2 == 0
            and not frame.get("Reset", False)
        ):
            saved_frames += 1
    return saved_frames


def run_replay(
    request: ReplayRequest,
    *,
    repo_root: Path | None = None,
    command_runner: Callable[..., subprocess.CompletedProcess[str]] | None = None,
) -> dict[str, Any]:
    raw_sample = request.sample.lower()
    if raw_sample not in (*SUPPORTED_SAMPLES, "auto"):
        raise ReplayError(
            f"Unsupported sample {request.sample!r}; choose from {(*SUPPORTED_SAMPLES, 'auto')}"
        )
    if SEQUENCE_ID_PATTERN.fullmatch(request.sequence) is None:
        raise ReplayError(f"Sequence must be a numeric identifier such as '0000', got {request.sequence!r}")
    if request.frames is not None and request.frames <= 0:
        raise ReplayError(f"--frames must be a positive integer, got {request.frames}")
    if request.timeout_seconds <= 0:
        raise ReplayError(f"--timeout must be positive, got {request.timeout_seconds}")

    dataset_root = request.dataset_path.expanduser().resolve()
    if not dataset_root.is_dir():
        raise ReplayError(f"Dataset directory does not exist: {dataset_root}")
    output_root = request.output_dir.expanduser().resolve()
    if any(delimiter in str(path) for path in (dataset_root, output_root) for delimiter in (",", ";")):
        raise ReplayError("Dataset and output paths must not contain ',' or ';'; the sample --app-arg parser uses these delimiters")

    sequence_json_path = dataset_root / f"{request.sequence}.json"
    if not sequence_json_path.is_file():
        raise ReplayError(f"Sequence metadata file does not exist: {sequence_json_path}")
    try:
        sequence_metadata = json.loads(sequence_json_path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise ReplayError(f"Cannot parse sequence metadata {sequence_json_path}: {error}") from error
    if not isinstance(sequence_metadata, dict):
        raise ReplayError("Sequence metadata must be a JSON object")

    scale_dir = _select_scale(dataset_root, request.sequence, request.scale, sequence_metadata)
    sample = (
        detect_dataset_sample(dataset_root, scale_dir, request.sequence)
        if raw_sample == "auto"
        else raw_sample
    )
    if request.variants is None:
        dataset_config, dataset_config_path = read_dataset_config(dataset_root, sample=sample)
        variants_to_run = build_variants(dataset_config=dataset_config)
        merged_dataset_config_path: Path | None = dataset_config_path
        ignored_dataset_config_path: Path | None = None
    else:
        variants_to_run = request.variants
        raw_cfg_path = dataset_root / "config.json"
        resolved_cfg_path = raw_cfg_path.resolve() if raw_cfg_path.exists() else None
        if request.dataset_config_merged:
            merged_dataset_config_path = resolved_cfg_path
            ignored_dataset_config_path = None
        else:
            merged_dataset_config_path = None
            ignored_dataset_config_path = resolved_cfg_path
    if not variants_to_run:
        raise ReplayError("At least one replay variant is required")
    for variant in variants_to_run:
        if (
            re.fullmatch(r"[A-Za-z0-9._-]+", variant.variant_id) is None
            or variant.variant_id in (".", "..")
        ):
            raise ReplayError("variant_id must be a non-empty filename-safe directory name")
    if sample != "nfru" and any(variant.transpose_view_projection is not None for variant in variants_to_run):
        raise ReplayError("TransposeViewProjectionOnLoad applies only to NFRU replay")
    if sample != "nfru" and any(variant.tonemap is not None for variant in variants_to_run):
        raise ReplayError("Tonemap applies only to NFRU replay")
    frames_meta = sequence_metadata.get("Frames")
    if not isinstance(frames_meta, list) or not frames_meta:
        raise ReplayError("Sequence metadata must contain a non-empty Frames array")
    available_frames = len(frames_meta) if sample == "nss" else (len(frames_meta) + 1) // 2
    available_frames = _contiguous_available_steps(
        dataset_root, sample, scale_dir, request.sequence, available_frames
    )
    replay_frames = (
        available_frames if request.frames is None else min(request.frames, available_frames)
    )
    default_reverse_z = sequence_metadata.get("ReverseZ")
    if default_reverse_z is not None and not isinstance(default_reverse_z, bool):
        raise ReplayError("Sequence metadata ReverseZ must be a boolean")
    default_cancellation = sequence_metadata.get("MotionVectorsJitterCancellation", False)
    if not isinstance(default_cancellation, bool):
        raise ReplayError("Sequence metadata MotionVectorsJitterCancellation must be a boolean")

    if output_root == dataset_root or dataset_root in output_root.parents:
        raise ReplayError("--output-dir must be outside the dataset root to keep the dataset read-only")
    output_root.mkdir(parents=True, exist_ok=True)

    resolved_repo_root = (
        repo_root.resolve()
        if repo_root is not None
        else Path(__file__).resolve().parents[3]
    )
    binary = (
        discover_sample_binary(resolved_repo_root, request.binary_path)
        if not request.dry_run or request.binary_path is not None
        else (request.binary_path or Path("vulkan_samples"))
    )
    env = _prepare_runtime_environment(resolved_repo_root, request.vk_emul_layer_path)
    runner = command_runner or subprocess.run

    needs_default_exposure = False
    positive_frame_exposures: list[float] = []
    if isinstance(frames_meta, list):
        for f_entry in frames_meta:
            if isinstance(f_entry, dict):
                exp_val = f_entry.get("Exposure", 1.0)
                if isinstance(exp_val, (int, float)) and not isinstance(exp_val, bool):
                    try:
                        exposure = float(exp_val)
                    except OverflowError as error:
                        raise ReplayError("Sequence Exposure is outside the supported numeric range") from error
                    if not math.isfinite(exposure):
                        raise ReplayError("Sequence Exposure must be finite")
                    if exposure <= 0.0:
                        needs_default_exposure = True
                    else:
                        positive_frame_exposures.append(exposure)
    fallback_exposure = DEFAULT_NFRU_EXPOSURE if sample == "nfru" else 1.0
    dataset_exposure = (
        positive_frame_exposures[0]
        if positive_frame_exposures and not needs_default_exposure
        else fallback_exposure
    )

    expected_saved = _expected_saved_frame_count(sample, replay_frames, sequence_metadata)
    variant_results: list[dict[str, Any]] = []
    variants_root = output_root / "results"
    try:
        variants_root.mkdir()
    except OSError as error:
        raise ReplayError(
            f"Cannot create fresh replay variant directory {variants_root}: {error}. "
            "Use a new --output-dir for each replay, including dry runs."
        ) from error

    for variant in variants_to_run:
        variant_dir = variants_root / variant.variant_id
        variant_output_root = variant_dir / "output"
        try:
            variant_dir.mkdir()
            variant_output_root.mkdir()
        except OSError as error:
            raise ReplayError(f"Cannot create replay variant directory {variant_dir}: {error}") from error

        used_default_exposure_fallback = variant.exposure is None and needs_default_exposure
        effective_variant = (
            replace(variant, exposure=fallback_exposure)
            if used_default_exposure_fallback
            else variant
        )

        config_path = variant_dir / "config.json"
        config_path.write_text(
            json.dumps(effective_variant.to_config_dict(), indent=2) + "\n",
            encoding="utf-8",
        )
        log_path = variant_dir / "replay.log"

        if sample == "nss":
            output_exr_dir = variant_output_root / f"nss_{scale_dir}" / request.sequence
            app_args = [
                f"NSS_DATASET_DIR={dataset_root}",
                f"NSS_DATASET_SEQUENCE={request.sequence}",
                f"NSS_CONFIG_PATH={config_path}",
                "NSS_SAVE_EXR=1",
                f"NSS_OUTPUT_DIR={variant_output_root}",
            ]
            if request.scale is not None:
                app_args.append(f"NSS_SCALE_FACTOR={scale_dir[1:].replace('_', '.')}")
            if request.use_compute is not None:
                app_args.append(f"NSS_USE_COMPUTE={'1' if request.use_compute else '0'}")
        else:
            output_exr_dir = variant_output_root / f"nfru_{scale_dir}" / request.sequence
            app_args = [
                f"NFRU_DATASET_DIR={dataset_root}",
                f"NFRU_DATASET_SEQUENCE={request.sequence}",
                f"NFRU_CONFIG_PATH={config_path}",
                "NFRU_SAVE_EXR=1",
                f"NFRU_OUTPUT_DIR={variant_output_root}",
            ]
            if request.scale is not None:
                app_args.append(f"NFRU_SCALE_FACTOR={scale_dir[1:].replace('_', '.')}")
            if request.use_compute is not None:
                app_args.append(f"NFRU_USE_FRAGMENT={'0' if request.use_compute else '1'}")

        # Platform::main_loop_frame() pre-renders the first frame before StopAfter::on_update().
        stop_after_count = max(1, replay_frames - 1)
        cmd = [
            str(binary),
            "sample",
            sample,
            "--offscreen",
            "--hideui",
            "--always-render",
            "--stop-after-frame",
            str(stop_after_count),
            "--force-close",
            "--log-file",
            str(log_path),
        ]
        for arg in app_args:
            cmd.extend(["--app-arg", arg])

        manifest_params = effective_variant.to_manifest_parameters(
            default_reverse_z,
            default_cancellation,
            True if sample == "nfru" else None,
            dataset_exposure,
            True if sample == "nfru" else None,
        )

        if request.dry_run:
            variant_results.append(
                {
                    "variant_id": variant.variant_id,
                    "status": "DRY_RUN",
                    "parameters": manifest_params,
                    "config_path": config_path.relative_to(variants_root).as_posix(),
                    "log_path": log_path.relative_to(variants_root).as_posix(),
                    "output_exr_dir": output_exr_dir.relative_to(variants_root).as_posix(),
                    "expected_saved_frames": expected_saved,
                    "saved_frame_count": 0,
                    "exit_code": None,
                    "command": cmd,
                    "failure_reasons": [],
                }
            )
            continue

        samples_cwd = resolved_repo_root / "samples"
        run_cwd = samples_cwd if (samples_cwd / "shaders").is_dir() else resolved_repo_root
        try:
            completed = runner(
                cmd,
                cwd=str(run_cwd),
                env=env,
                capture_output=True,
                text=True,
                timeout=request.timeout_seconds,
                check=False,
            )
            exit_code = int(completed.returncode)
            if not log_path.is_file() and (completed.stdout or completed.stderr):
                log_path.write_text(
                    f"[runner] Captured process output:\n{completed.stdout or ''}\n{completed.stderr or ''}",
                    encoding="utf-8",
                )
            expected_context_flags = {
                "motionVectorsJitterCancellation": (
                    effective_variant.motion_vectors_jitter_cancellation
                    if effective_variant.motion_vectors_jitter_cancellation is not None else default_cancellation
                ),
                "depthInverted": (
                    (bool(default_reverse_z) ^ effective_variant.flip_depth)
                    if effective_variant.reverse_z is None
                    else bool(effective_variant.reverse_z)
                ),
            }
            passed, reasons, saved_count = verify_replay_log(
                log_path,
                sample,
                exit_code,
                output_exr_dir,
                expected_saved,
                expected_context_flags=expected_context_flags,
            )
        except subprocess.TimeoutExpired:
            exit_code = -1
            passed = False
            saved_count = (
                len(list(output_exr_dir.glob("*.exr")))
                if output_exr_dir.is_dir()
                else 0
            )
            reasons = [f"Sample execution timed out after {request.timeout_seconds}s"]
        except OSError as error:
            exit_code = -1
            passed = False
            saved_count = 0
            reasons = [f"Sample execution failed: {error}"]

        variant_results.append(
            {
                "variant_id": variant.variant_id,
                "status": "PASS" if passed else "FAIL",
                "parameters": manifest_params,
                "config_path": config_path.relative_to(variants_root).as_posix(),
                "log_path": log_path.relative_to(variants_root).as_posix(),
                "output_exr_dir": output_exr_dir.relative_to(variants_root).as_posix(),
                "expected_saved_frames": expected_saved,
                "saved_frame_count": saved_count,
                "exit_code": exit_code,
                "command": cmd,
                "failure_reasons": reasons,
            }
        )

    if request.dry_run:
        overall_status = "DRY_RUN"
    elif all(v["status"] == "PASS" for v in variant_results):
        overall_status = "PASS"
    else:
        overall_status = "FAIL"

    input_color_space: str | None = None
    if request.validation_report_path is not None:
        val_path = Path(request.validation_report_path).expanduser().resolve()
        if val_path.is_file():
            try:
                val_data = json.loads(val_path.read_text(encoding="utf-8"))
                if isinstance(val_data, dict):
                    ics_map = val_data.get("input_color_spaces")
                    if isinstance(ics_map, dict) and isinstance(ics_map.get(request.sequence), str):
                        input_color_space = ics_map[request.sequence]
                    else:
                        for seq_entry in val_data.get("sequences") or []:
                            if (
                                isinstance(seq_entry, dict)
                                and seq_entry.get("sequence") == request.sequence
                                and isinstance(seq_entry.get("input_color_space"), str)
                            ):
                                input_color_space = seq_entry["input_color_space"]
                                break
            except (OSError, UnicodeDecodeError, json.JSONDecodeError):
                pass

    manifest = {
        "schema_version": 1,
        "dataset": str(dataset_root),
        "workspace": str(output_root),
        "validation_report": str(request.validation_report_path) if request.validation_report_path is not None else None,
        "sample": sample,
        "sequence": request.sequence,
        "scale": scale_dir,
        "requested_frames": replay_frames,
        "frame_limit": request.frames,
        "available_frames": available_frames,
        "dataset_reverse_z": default_reverse_z,
        "dataset_config": str(merged_dataset_config_path) if merged_dataset_config_path is not None else None,
        "ignored_dataset_config": str(ignored_dataset_config_path) if ignored_dataset_config_path is not None else None,
        "dataset_exposure": dataset_exposure,
        "input_color_space": input_color_space,
        "expected_saved_frames": expected_saved,
        "status": overall_status,
        "variants": variant_results,
    }
    manifest_path = variants_root / "replay-manifest.json"
    manifest_path.write_text(
        json.dumps(manifest, indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )
    return manifest
