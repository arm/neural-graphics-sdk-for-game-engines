# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

from datetime import datetime
import json
from pathlib import Path
import re


SDK_ROOT = Path(__file__).resolve().parents[2]
AGENTS_OUTPUT_DIR = SDK_ROOT / "agents_output"
SAFE_SKILL_RE = re.compile(r"^[a-z0-9][a-z0-9._-]*\Z")
SEQUENCE_ID_RE = re.compile(r"^[0-9]+\Z")


class WorkspacePathError(ValueError):
    pass


def dataset_slug(dataset_path: str | Path) -> str:
    name = Path(dataset_path).expanduser().resolve().name
    return re.sub(r"[^A-Za-z0-9._-]+", "_", name).strip("._-") or "dataset"


def timestamp_slug(now: datetime | None = None) -> str:
    instant = now if now is not None else datetime.now()
    return instant.strftime("%Y%m%d-%H%M%S")


def create_skill_workspace(
    skill_name: str,
    explicit_dir: str | Path | None = None,
    *,
    base_dir: Path | None = None,
    now: datetime | None = None,
) -> Path:
    if explicit_dir is not None:
        expanded = Path(explicit_dir).expanduser()
        if expanded.is_symlink():
            raise WorkspacePathError(f"Refusing symlink workspace directory: {expanded}")
        return expanded.resolve()

    normalized_skill = skill_name.strip().lower()
    if SAFE_SKILL_RE.fullmatch(normalized_skill) is None:
        raise WorkspacePathError(f"Invalid skill workspace prefix: {skill_name!r}")

    root = (base_dir or AGENTS_OUTPUT_DIR).expanduser().resolve()
    stamp = timestamp_slug(now)
    candidate = root / f"{normalized_skill}-{stamp}"
    if not candidate.exists() and not candidate.is_symlink():
        return candidate

    suffix = 1
    while True:
        numbered = root / f"{normalized_skill}-{stamp}-{suffix:02d}"
        if not numbered.exists() and not numbered.is_symlink():
            return numbered
        suffix += 1


def _extract_payload_sequences(payload: dict[str, object]) -> set[str]:
    seqs: set[str] = set()
    seq_str = payload.get("sequence")
    if isinstance(seq_str, str) and SEQUENCE_ID_RE.fullmatch(seq_str):
        seqs.add(seq_str)
    rec = payload.get("replay_recommendation")
    rec_seqs = rec.get("sequences") if isinstance(rec, dict) else None
    if isinstance(rec_seqs, dict):
        seqs.update(k for k in rec_seqs if isinstance(k, str) and SEQUENCE_ID_RE.fullmatch(k))
    raw_seqs = payload.get("sequences")
    if isinstance(raw_seqs, list):
        for seq_entry in raw_seqs:
            if isinstance(seq_entry, dict):
                s = seq_entry.get("sequence")
                if isinstance(s, str) and SEQUENCE_ID_RE.fullmatch(s):
                    seqs.add(s)
    return seqs


def _read_workspace_identity(child_dir: Path) -> tuple[str | None, set[str]]:
    if not child_dir.is_dir() or child_dir.is_symlink():
        return None, set()
    candidates = [
        child_dir / "summary.json",
        child_dir / "reports" / "variant-plan.json",
        child_dir / "reports" / "spec-check.json",
        child_dir / "results" / "replay-manifest.json",
    ]
    try:
        sub_entries = sorted(child_dir.iterdir(), key=lambda p: p.name)
    except OSError:
        sub_entries = []
    for sub in sub_entries:
        if sub.is_dir() and not sub.is_symlink() and sub.name not in ("reports", "results", "videos", "artifacts"):
            try:
                candidates.extend(sorted(sub.glob("*.json")))
            except OSError:
                pass
            res_manifest = sub / "results" / "replay-manifest.json"
            if res_manifest.is_file():
                candidates.append(res_manifest)

    dataset_id: str | None = None
    sequences: set[str] = set()
    for json_path in candidates:
        if not json_path.is_file() or json_path.is_symlink():
            continue
        try:
            payload = json.loads(json_path.read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError):
            continue
        if not isinstance(payload, dict):
            continue
        if dataset_id is None:
            raw_ds = payload.get("dataset")
            if isinstance(raw_ds, str) and raw_ds:
                try:
                    dataset_id = str(Path(raw_ds).expanduser().resolve())
                except OSError:
                    dataset_id = raw_ds
        sequences.update(_extract_payload_sequences(payload))
    return dataset_id, sequences


def _is_empty_directory(path: Path) -> bool:
    try:
        return path.is_dir() and not path.is_symlink() and next(path.iterdir(), None) is None
    except OSError as error:
        raise WorkspacePathError(f"Cannot inspect workspace directory {path}: {error}") from error


def _read_skill_sequences(skill_dir: Path) -> set[str]:
    if not skill_dir.is_dir() or skill_dir.is_symlink():
        return set()
    seqs: set[str] = set()
    try:
        paths = sorted(skill_dir.glob("*.json"))
    except OSError:
        paths = []
    manifest = skill_dir / "results" / "replay-manifest.json"
    if manifest.is_file():
        paths.append(manifest)
    for p in paths:
        if not p.is_file() or p.is_symlink():
            continue
        try:
            payload = json.loads(p.read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError):
            continue
        if isinstance(payload, dict):
            seqs.update(_extract_payload_sequences(payload))
    return seqs


def resolve_dataset_workspace(
    batch_root: Path,
    dataset_path: str | Path,
    *,
    sequence: str | None = None,
    target_skill: str | None = None,
    reuse_existing_dataset: bool = True,
    reserved_names: set[str] | None = None,
) -> Path:
    """Resolve or allocate a collision-safe per-dataset child workspace under batch_root."""
    if sequence is not None and SEQUENCE_ID_RE.fullmatch(sequence) is None:
        raise WorkspacePathError(
            f"Sequence must be a numeric identifier such as '0000', got {sequence!r}"
        )
    resolved_batch = batch_root.expanduser().resolve()
    resolved_ds = str(Path(dataset_path).expanduser().resolve())
    base_slug = dataset_slug(dataset_path)
    reserved = reserved_names or set()

    if reuse_existing_dataset and resolved_batch.is_dir() and not batch_root.is_symlink():
        try:
            entries = sorted(resolved_batch.iterdir(), key=lambda p: p.name)
        except OSError as error:
            raise WorkspacePathError(f"Cannot inspect batch workspace {resolved_batch}: {error}") from error
        for entry in entries:
            if not entry.is_dir() or entry.is_symlink():
                continue
            recorded_ds, recorded_seqs = _read_workspace_identity(entry)
            if recorded_ds != resolved_ds:
                continue
            if sequence is not None and recorded_seqs and sequence not in recorded_seqs:
                continue
            if target_skill is not None and sequence is not None:
                skill_seqs = _read_skill_sequences(entry / target_skill)
                if skill_seqs and sequence not in skill_seqs:
                    continue
            return entry

    def _slot_available(candidate: Path) -> bool:
        if candidate.is_symlink():
            raise WorkspacePathError(f"Refusing symlink dataset workspace directory: {candidate}")
        if resolved_batch not in candidate.resolve().parents:
            raise WorkspacePathError(f"Dataset workspace escapes batch root ({resolved_batch}): {candidate}")
        if candidate.name in reserved:
            return False
        if not candidate.exists():
            return True
        return _is_empty_directory(candidate)

    primary = resolved_batch / base_slug
    if _slot_available(primary):
        return primary

    if sequence is not None:
        seq_candidate = resolved_batch / f"{base_slug}_{sequence}"
        if _slot_available(seq_candidate):
            return seq_candidate

    suffix = 1
    while True:
        numbered = resolved_batch / f"{base_slug}_{suffix:02d}"
        if _slot_available(numbered):
            return numbered
        suffix += 1


def resolve_dataset_skill_paths(
    *,
    batch_prefix: str,
    dataset_path: str | Path,
    skill_name: str,
    sequence: str | None = None,
    batch_root: str | Path | None = None,
    base_dir: Path | None = None,
    now: datetime | None = None,
) -> tuple[Path, Path, Path]:
    """Return (batch_root, dataset_workspace, skill_dir) for dataset-centric skill outputs."""
    normalized_skill = skill_name.strip().lower()
    if SAFE_SKILL_RE.fullmatch(normalized_skill) is None:
        raise WorkspacePathError(f"Invalid skill directory name: {skill_name!r}")

    resolved_batch = create_skill_workspace(
        batch_prefix,
        batch_root,
        base_dir=base_dir,
        now=now,
    )
    ensure_outside_dataset(resolved_batch, dataset_path, label="--batch-root")
    ds_ws = resolve_dataset_workspace(
        resolved_batch,
        dataset_path,
        sequence=sequence,
        target_skill=normalized_skill,
    )
    skill_dir = ds_ws / normalized_skill
    if skill_dir.is_symlink():
        raise WorkspacePathError(f"Refusing symlink skill directory: {skill_dir}")
    ensure_outside_dataset(skill_dir, dataset_path, label="skill output directory")
    return resolved_batch, ds_ws, skill_dir


def infer_enclosing_dataset_root(input_dir: str | Path, max_levels: int = 4) -> Path | None:
    resolved = Path(input_dir).expanduser().resolve()
    candidates = [resolved, *list(resolved.parents)[:max_levels]]
    for directory in candidates:
        try:
            if any(
                entry.is_file() and entry.suffix.lower() == ".json" and entry.stem.isdigit()
                for entry in directory.iterdir()
            ):
                return directory
        except OSError:
            continue
    return None


def ensure_outside_dataset(
    target_path: str | Path,
    dataset_root: str | Path,
    label: str = "output path",
) -> Path:
    try:
        resolved_target = Path(target_path).expanduser().resolve()
        resolved_dataset = Path(dataset_root).expanduser().resolve()
    except (OSError, RuntimeError) as error:
        raise WorkspacePathError(f"Cannot resolve {label}: {error}") from error

    if resolved_target == resolved_dataset or resolved_dataset in resolved_target.parents:
        raise WorkspacePathError(
            f"{label} must be outside the dataset root ({resolved_dataset}) to preserve read-only source data."
        )
    return resolved_target


def write_text_safely(
    path: str | Path,
    content: str,
    *,
    dataset_root: str | Path | None = None,
    label: str = "output file",
) -> Path:
    target = Path(path).expanduser()
    if target.is_symlink() or target.parent.is_symlink():
        raise WorkspacePathError(f"Refusing to write through symlink {label}: {target}")
    resolved = (
        ensure_outside_dataset(target, dataset_root, label=label)
        if dataset_root is not None
        else target.resolve()
    )
    try:
        resolved.parent.mkdir(parents=True, exist_ok=True)
        resolved.write_text(content, encoding="utf-8")
    except OSError as error:
        raise WorkspacePathError(f"Could not write {label} {resolved}: {error}") from error
    return resolved
