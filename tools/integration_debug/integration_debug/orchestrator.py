# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from __future__ import annotations

from dataclasses import dataclass
import json
from pathlib import Path
import sys
from typing import Any, Callable, Sequence


TOOLS_DIR = Path(__file__).resolve().parents[2]
for _sub in (
    TOOLS_DIR,
    TOOLS_DIR / "dataset_validator",
    TOOLS_DIR / "dataset_replay",
    TOOLS_DIR / "video_generator",
):
    if str(_sub) not in sys.path:
        sys.path.insert(0, str(_sub))

from common import (  # noqa: E402
    AGENTS_OUTPUT_DIR,
    WorkspacePathError,
    count_grouped_findings,
    create_skill_workspace,
    ensure_outside_dataset,
    evaluate_integration_report_status,
    render_batch_markdown,
    render_replay_markdown,
    render_validator_markdown,
    render_variant_plan_markdown,
    render_video_markdown,
    resolve_dataset_workspace,
    write_text_safely,
)
from dataset_replay import (  # noqa: E402
    ReplayError,
    ReplayRequest,
    build_variants,
    normalize_scale_factor,
    read_dataset_config,
    run_replay,
)
from dataset_validator import (  # noqa: E402
    ValidationError,
    VariantPlanError,
    attach_nss_diagnostics,
    build_variant_plan_from_reports,
    infer_dataset_profile,
    read_dataset_exposure_override,
    resolve_dataset_scale,
    validate_dataset,
    validate_replay_manifest,
)
from video_generator import VideoError, generate_videos_from_manifest  # noqa: E402
from .html_report import (  # noqa: E402
    HtmlReportError,
    _apply_visual_qa_resolutions_to_pre_validation,
    collect_workspace_data,
    generate_workspace_html_report,
)


DEFAULT_WORKSPACE_PREFIX = "dataset-validation"
STAGE2_STEPS_BY_SAMPLE: dict[str, tuple[tuple[str, str], ...]] = {
    "nss": (
        ("motion", "motion-analysis"),
        ("depth", "depth-analysis"),
        ("jitter", "jitter-analysis"),
        ("exposure", "exposure-analysis"),
    ),
    "nfru": (
        ("motion", "motion-analysis"),
        ("depth", "depth-analysis"),
        ("optical-flow", "optical-flow-analysis"),
    ),
}


def _workspace_matches_sequence(
    workspace_dir: Path,
    variant_plan: dict[str, Any],
    sequence: str,
) -> bool:
    summary_path = workspace_dir / "summary.json"
    if summary_path.is_file() and not summary_path.is_symlink():
        try:
            summary_obj = _load_json_object(summary_path, f"{workspace_dir.name}/summary.json")
            recorded_seq = summary_obj.get("sequence")
            if isinstance(recorded_seq, str) and recorded_seq:
                return recorded_seq == sequence
        except IntegrationDebugError:
            pass
    rec_seqs = (variant_plan.get("replay_recommendation") or {}).get("sequences") or {}
    return sequence in rec_seqs


class IntegrationDebugError(RuntimeError):
    pass


@dataclass(frozen=True)
class IntegrationDebugConfig:
    dataset_paths: tuple[Path, ...]
    technique: str = "auto"
    sequence: str = "0000"
    scale: str | None = None
    frames: int | None = None
    fps: int = 30
    video_tonemap: str = "auto"
    diagnostic_frames: str = "auto"
    output_dir: Path | None = None
    batch_root: Path | None = None
    binary_path: Path | None = None
    vk_emul_layer_path: Path | None = None
    use_compute: bool | None = None
    timeout_seconds: float = 600.0
    enable_replay: bool = False
    enable_video: bool = True
    dry_run_replay: bool = False
    batch_config_path: Path | None = None


def _resolve_dataset_profile(dataset_root: Path, technique: str, scale: str | None, sequence: str) -> tuple[str, str]:
    inferred = infer_dataset_profile(dataset_root, scale=scale, sequence=sequence)
    if technique == "auto":
        sample = "nfru" if inferred.startswith("nfru-") else "nss"
        return sample, inferred
    if technique == "nss":
        return "nss", "nss-replay-v1"
    if technique == "nfru":
        if inferred.startswith("nfru-"):
            return "nfru", inferred
        return "nfru", "nfru-replay-v1"
    raise IntegrationDebugError(f"Unsupported technique: {technique!r}")


def _integration_stage_label(sample: str | None) -> str:
    if sample == "nss":
        return "NSS Integration Validation"
    if sample == "nfru":
        return "NFRU Integration Validation"
    return "Integration Validation"


def _skill_display_title(skill: str | None) -> str:
    mapping = {
        "nss-integration-debug": "NSS Integration Debug",
        "nfru-integration-debug": "NFRU Integration Debug",
        "dataset-integration-debug": "Dataset Integration Debug",
        "integration-debug": "Integration Debug",
    }
    raw = str(skill or "integration-debug")
    return mapping.get(raw, raw.replace("-", " ").title())


def _render_single_summary_markdown(summary: dict[str, Any]) -> str:
    stages = summary.get("stages") or {}
    lines = [
        f"# {_skill_display_title(summary.get('skill'))} Summary",
        "",
        f"- **Overall Status**: `{summary.get('status')}` (`replayable={summary.get('replayable')}`)",
        f"- **Dataset**: `{summary.get('dataset')}`",
        f"- **Technique / Profile**: `{summary.get('sample')}` (`{summary.get('profile')}`)",
        f"- **Sequence**: `{summary.get('sequence')}` · **Scale**: `{summary.get('scale')}`",
        f"- **Interactive HTML Report**: [index.html](index.html)",
        "",
        "## Pipeline Stages",
        "",
        "| Stage | Status | Artifact |",
        "|---|---|---|",
    ]
    for stage_key, stage_info in stages.items():
        if not isinstance(stage_info, dict):
            continue
        stage_label = stage_info.get("label") or stage_key.replace("_", " ").title()
        links: list[str] = []
        art = stage_info.get("report")
        if art:
            links.append(f"[{art}]({art})")
        post_art = stage_info.get("post_validation_report")
        if post_art:
            links.append(f"[{post_art}]({post_art})")
        for sub_art in stage_info.get("sub_reports") or []:
            if isinstance(sub_art, str):
                links.append(f"[{sub_art}]({sub_art})")
        link_cell = " · ".join(links) if links else "—"
        lines.append(f"| {stage_label} | `{stage_info.get('status')}` | {link_cell} |")
    if summary.get("replayable") is False:
        lines.extend(["", "## Unreplayable Blocking Issues", ""])
        blocking = summary.get("blocking_findings") or []
        if blocking:
            for item in blocking:
                if not isinstance(item, dict):
                    continue
                cid = item.get("check_id") or "unknown"
                sev = item.get("severity") or "error"
                cnt = int(item.get("count") or 1)
                seq = item.get("sequence")
                meta_parts = [f"`{sev}`"]
                if cnt > 1:
                    meta_parts.append(f"{cnt} occurrences")
                if seq:
                    meta_parts.append(f"seq `{seq}`")
                lines.append(
                    f"- **`{cid}`** ({', '.join(meta_parts)}): {item.get('message') or ''}"
                )
                if item.get("remediation"):
                    lines.append(f"  - **Remediation**: {item['remediation']}")
        else:
            lines.append(
                "- Dataset Spec Check marked `replayable=false`; inspect [reports/spec-check.md](reports/spec-check.md) and resolve capture errors before replaying."
            )
    if summary.get("notes"):
        lines.extend(["", "## Notes", ""])
        for note in summary["notes"]:
            lines.append(f"- {note}")
    return "\n".join(lines) + "\n"


def _load_json_object(path: Path, label: str) -> dict[str, Any]:
    if path.is_symlink() or not path.is_file():
        raise IntegrationDebugError(f"Missing {label}: {path}")
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise IntegrationDebugError(f"Invalid JSON in {label} ({path}): {error}") from error
    if not isinstance(data, dict):
        raise IntegrationDebugError(f"Expected JSON object in {label}: {path}")
    return data


def _stage2_step_status(step_payload: dict[str, Any]) -> str:
    return evaluate_integration_report_status(step_payload, exclude_spec_check=True)


def _load_reusable_offline_reports(
    workspace_dir: Path,
    dataset_root: Path,
    sample: str,
    scale_dir: str,
    sequence: str,
) -> tuple[str, dict[str, dict[str, Any]], list[dict[str, Any]], dict[str, Any]]:
    reports_dir = workspace_dir / "reports"
    plan_path = reports_dir / "variant-plan.json"
    spec_path = reports_dir / "spec-check.json"
    variant_plan = _load_json_object(plan_path, "variant-plan.json")
    spec_dict = _load_json_object(spec_path, "spec-check.json")

    if (
        str(Path(variant_plan.get("dataset", "")).expanduser().resolve()) != str(dataset_root)
        or variant_plan.get("sample") != sample
        or variant_plan.get("scale") != scale_dir
    ):
        raise IntegrationDebugError(
            f"Existing workspace {workspace_dir} belongs to a different dataset, sample, or scale."
        )
    if not _workspace_matches_sequence(workspace_dir, variant_plan, sequence):
        raise IntegrationDebugError(
            f"Existing workspace {workspace_dir} does not match sequence {sequence!r}."
        )

    profile = str(variant_plan.get("profile") or spec_dict.get("profile") or ("nss-replay-v1" if sample == "nss" else "nfru-replay-v1"))
    spec_status = "FAIL" if spec_dict.get("status") in ("FAIL", "FATAL") or spec_dict.get("replayable") is False else "PASS"
    executed_dicts: list[dict[str, Any]] = [spec_dict]
    integration_sub_reports: list[str] = []
    integration_statuses: list[str] = []

    for _, stem in STAGE2_STEPS_BY_SAMPLE[sample]:
        cand = reports_dir / f"{stem}.json"
        if cand.is_file() and not cand.is_symlink():
            d = _load_json_object(cand, f"{stem}.json")
            executed_dicts.append(d)
            if d.get("status") != "NOT_APPLICABLE":
                integration_statuses.append(_stage2_step_status(d))
                integration_sub_reports.append(f"reports/{stem}.md")

    integration_status = (
        "FAIL"
        if any(s in ("FAIL", "FATAL") for s in integration_statuses)
        else ("PASS" if integration_statuses else "NOT_RUN")
    )
    stages: dict[str, dict[str, Any]] = {
        "dataset_spec_check": {
            "label": "Dataset Spec Check",
            "status": spec_status,
            "report": "reports/spec-check.md",
        },
        "integration_validation": {
            "label": _integration_stage_label(sample),
            "status": integration_status,
            "report": "reports/variant-plan.md",
            "sub_reports": integration_sub_reports,
        },
        "dataset_replay": {
            "label": "Dataset Replay",
            "status": "NOT_RUN",
            "report": None,
        },
        "video_generation": {
            "label": "Video Generation",
            "status": "NOT_RUN",
            "report": None,
        },
    }
    return profile, stages, executed_dicts, variant_plan


def _is_existing_batch_root(directory: Path) -> bool:
    if not directory.exists() or directory.is_symlink() or not directory.is_dir():
        return False
    try:
        if directory.resolve() == AGENTS_OUTPUT_DIR.resolve():
            return False
    except OSError:
        return False
    if (directory / "reports").exists() or (directory / "results").exists():
        return False
    batch_summary = directory / "summary.json"
    has_batch_marker = (directory / "index.html").is_file()
    if batch_summary.is_file() and not batch_summary.is_symlink():
        try:
            has_batch_marker = has_batch_marker or (
                json.loads(batch_summary.read_text(encoding="utf-8")).get("mode") == "batch"
            )
        except (OSError, UnicodeDecodeError, json.JSONDecodeError):
            pass
    if not has_batch_marker:
        return False
    try:
        return any(
            child.is_dir()
            and not child.is_symlink()
            and (
                (child / "reports" / "variant-plan.json").is_file()
                or (child / "index.html").is_file()
            )
            for child in directory.iterdir()
        )
    except OSError:
        return False


def _refresh_batch_summary_files(root_workspace: Path, top_skill: str | None = None) -> dict[str, Any]:
    batch_html = generate_workspace_html_report(root_workspace)
    children: list[dict[str, Any]] = []
    for entry in sorted(root_workspace.iterdir(), key=lambda p: p.name):
        if not entry.is_dir() or entry.is_symlink():
            continue
        sum_path = entry / "summary.json"
        if sum_path.is_file() and not sum_path.is_symlink():
            children.append(_load_json_object(sum_path, f"{entry.name}/summary.json"))
        elif (entry / "index.html").is_file() and not (entry / "index.html").is_symlink():
            try:
                cdata = collect_workspace_data(entry)
                if cdata.get("mode") == "single":
                    pre_sum = ((cdata.get("pre_validation") or {}).get("summary") or {}).get("findings") or {}
                    children.append({
                        "skill": "dataset-validation",
                        "dataset": cdata.get("dataset"),
                        "workspace": str(entry),
                        "html_report": str(entry / "index.html"),
                        "sample": cdata.get("sample"),
                        "profile": cdata.get("profile"),
                        "sequence": cdata.get("sequence") or "0000",
                        "scale": cdata.get("scale") or "x2",
                        "status": cdata.get("overall_status") or "PASS",
                        "errors": pre_sum.get("errors", 0),
                        "warnings": pre_sum.get("warnings", 0),
                    })
            except HtmlReportError:
                pass

    child_samples = {c.get("sample") for c in children if c.get("sample")}
    if len(child_samples) > 1:
        top_skill = "integration-debug"
    elif not top_skill:
        existing_batch_sum = root_workspace / "summary.json"
        if existing_batch_sum.is_file() and not existing_batch_sum.is_symlink():
            top_skill = str(_load_json_object(existing_batch_sum, "batch summary.json").get("skill") or "")
    if not top_skill:
        top_skill = (
            f"{next(iter(child_samples))}-integration-debug"
            if len(child_samples) == 1
            else "integration-debug"
        )

    statuses = [str(c.get("status", "PASS")) for c in children]
    batch_status = "FAIL" if any(s in ("FAIL", "FATAL") for s in statuses) else "PASS"

    batch_items = [
        {
            "name": Path(c["workspace"]).name,
            "sequence": c.get("sequence", "0000"),
            "profile_or_sample": f"{c.get('sample')} ({c.get('profile')})",
            "status": "FAIL" if c.get("status") in ("FAIL", "FATAL") else c.get("status"),
            "errors": c.get("errors", 0),
            "warnings": c.get("warnings", 0),
            "report_path": Path(c["workspace"]) / "index.html",
        }
        for c in children
    ]
    batch_payload = {
        "schema_version": 1,
        "mode": "batch",
        "skill": top_skill,
        "workspace": str(root_workspace),
        "html_report": str(batch_html),
        "status": batch_status,
        "datasets": children,
    }
    write_text_safely(
        root_workspace / "summary.json",
        json.dumps(batch_payload, indent=2, ensure_ascii=False) + "\n",
        label="batch summary.json",
    )
    write_text_safely(
        root_workspace / "summary.md",
        render_batch_markdown(
            f"{_skill_display_title(top_skill)} Batch Summary",
            top_skill,
            batch_items,
            markdown_dir=root_workspace,
        ),
        label="batch summary.md",
    )
    return batch_payload


def _run_single_dataset_debug(
    dataset_path: Path,
    workspace_dir: Path,
    cfg: IntegrationDebugConfig,
    *,
    repo_root: Path | None = None,
    command_runner: Callable[..., Any] | None = None,
    refresh_parent_batch: bool = True,
) -> dict[str, Any]:
    dataset_root = dataset_path.expanduser().resolve()
    if not dataset_root.is_dir():
        raise IntegrationDebugError(f"Dataset directory does not exist: {dataset_root}")

    explicit_scale_dir = normalize_scale_factor(cfg.scale)[0] if cfg.scale is not None else None
    scale_dir = explicit_scale_dir or resolve_dataset_scale(dataset_root, sequence=cfg.sequence)
    ensure_outside_dataset(workspace_dir, dataset_root, label="--output-dir")
    want_replay = bool(cfg.enable_replay or cfg.dry_run_replay)
    has_existing_reports = (workspace_dir / "reports" / "variant-plan.json").is_file()
    has_existing_results = (workspace_dir / "results").exists() or (workspace_dir / "results").is_symlink()

    if has_existing_results:
        raise IntegrationDebugError(
            f"Workspace already contains replay results: {workspace_dir / 'results'}. Use a fresh --output-dir."
        )
    if (workspace_dir / "reports").exists() and not (want_replay and has_existing_reports):
        raise IntegrationDebugError(
            f"Workspace already contains integration-debug outputs: {workspace_dir}. "
            f"Pass --replay --output-dir {workspace_dir} to run variant replay in place, or use a fresh --output-dir."
        )

    sample, profile = _resolve_dataset_profile(dataset_root, cfg.technique, scale_dir, cfg.sequence)
    skill_name = f"{sample}-integration-debug"
    reports_dir = workspace_dir / "reports"
    artifacts_dir = reports_dir / "artifacts"
    plan_json_path = reports_dir / "variant-plan.json"
    notes: list[str] = []

    if want_replay and has_existing_reports:
        profile, stages, executed_report_dicts, variant_plan = _load_reusable_offline_reports(
            workspace_dir, dataset_root, sample, scale_dir, cfg.sequence
        )
        notes.append("Reused existing Stage 1 & Stage 2 offline diagnostic reports in place.")
        vqa_path = reports_dir / "visual-qa.json"
        if vqa_path.is_file() and not vqa_path.is_symlink():
            try:
                vqa_payload = _load_json_object(vqa_path, "reports/visual-qa.json")
            except IntegrationDebugError:
                vqa_payload = None
            if isinstance(vqa_payload, dict):
                locked_ov = ((vqa_payload.get("narrowed_config_recommendation") or {}).get("locked_overrides")) or {}
                if isinstance(locked_ov, dict) and locked_ov:
                    narrowed_plan = _apply_visual_qa_resolutions_to_pre_validation(variant_plan, vqa_payload)
                    if isinstance(narrowed_plan, dict):
                        variant_plan = narrowed_plan
                        write_text_safely(
                            plan_json_path,
                            json.dumps(variant_plan, indent=2, ensure_ascii=False) + "\n",
                            dataset_root=dataset_root,
                            label="variant-plan.json",
                        )
                        write_text_safely(
                            reports_dir / "variant-plan.md",
                            render_variant_plan_markdown(variant_plan),
                            dataset_root=dataset_root,
                            label="variant-plan.md",
                        )
                        notes.append(
                            "Applied pre-replay Visual QA locked overrides to variant-plan before replay: "
                            + ", ".join(f"{k}={v}" for k, v in locked_ov.items())
                            + "."
                        )
    else:
        reports_dir.mkdir(parents=True, exist_ok=True)
        stages = {}
        plan_report_paths: list[Path] = []
        executed_report_dicts = []
        exposure_override = read_dataset_exposure_override(dataset_root)

        # Stage 1: Dataset Spec Check
        spec_report = validate_dataset(
            dataset_root,
            profile,
            use_case="replay",
            scale=explicit_scale_dir,
            exposure_override=exposure_override,
            sequence_filter=cfg.sequence,
            check_mode="spec-check",
            skill="dataset-spec-check",
        )
        scale_dir = spec_report.scale
        spec_json_path = reports_dir / "spec-check.json"
        spec_md_path = reports_dir / "spec-check.md"
        spec_dict = spec_report.to_dict()
        executed_report_dicts.append(spec_dict)
        write_text_safely(spec_json_path, spec_report.to_json(), dataset_root=dataset_root, label="spec-check.json")
        write_text_safely(
            spec_md_path,
            render_validator_markdown(spec_dict, markdown_dir=reports_dir),
            dataset_root=dataset_root,
            label="spec-check.md",
        )
        plan_report_paths.append(spec_json_path)

        # Stage 2: NSS / NFRU Integration Validation
        analysis_steps = STAGE2_STEPS_BY_SAMPLE[sample]
        integration_sub_reports: list[str] = []
        integration_statuses: list[str] = []

        for mode, stem in analysis_steps:
            step_report = validate_dataset(
                dataset_root,
                profile,
                use_case="replay",
                scale=explicit_scale_dir,
                exposure_override=exposure_override,
                sequence_filter=cfg.sequence,
                check_mode=mode,
                skill=stem,
                artifacts_dir=artifacts_dir if mode in ("jitter", "depth") else None,
                artifact_base_dir=reports_dir,
            )
            if sample == "nss" and step_report.status != "NOT_APPLICABLE" and mode in ("jitter", "exposure"):
                diag_kind = "jitter" if mode == "jitter" else "histogram"
                diag_subdir = artifacts_dir / ("jitter_videos" if mode == "jitter" else "exposure")
                attach_nss_diagnostics(
                    step_report,
                    selected_diagnostics=(diag_kind,),
                    frames_selector=cfg.diagnostic_frames,
                    diagnostics_dir=diag_subdir,
                    artifact_base_dir=reports_dir,
                    exposure_override=exposure_override,
                )
            step_dict = step_report.to_dict()
            executed_report_dicts.append(step_dict)
            step_json = reports_dir / f"{stem}.json"
            step_md = reports_dir / f"{stem}.md"
            write_text_safely(step_json, step_report.to_json(), dataset_root=dataset_root, label=f"{stem}.json")
            write_text_safely(
                step_md,
                render_validator_markdown(step_dict, markdown_dir=reports_dir),
                dataset_root=dataset_root,
                label=f"{stem}.md",
            )
            if step_report.status != "NOT_APPLICABLE":
                integration_statuses.append(_stage2_step_status(step_dict))
                integration_sub_reports.append(f"reports/{stem}.md")
            plan_report_paths.append(step_json)

        # Build targeted variant plan
        variant_plan = build_variant_plan_from_reports(
            plan_report_paths,
            dataset_override=dataset_root,
            sequence_filter=cfg.sequence,
        )
        plan_md_path = reports_dir / "variant-plan.md"
        write_text_safely(
            plan_json_path,
            json.dumps(variant_plan, indent=2, ensure_ascii=False) + "\n",
            dataset_root=dataset_root,
            label="variant-plan.json",
        )
        write_text_safely(
            plan_md_path,
            render_variant_plan_markdown(variant_plan),
            dataset_root=dataset_root,
            label="variant-plan.md",
        )
        integration_status = (
            "FAIL"
            if any(s == "FAIL" for s in integration_statuses)
            else ("PASS" if integration_statuses else "NOT_RUN")
        )
        stages = {
            "dataset_spec_check": {
                "label": "Dataset Spec Check",
                "status": spec_report.status,
                "report": "reports/spec-check.md",
            },
            "integration_validation": {
                "label": _integration_stage_label(sample),
                "status": integration_status,
                "report": "reports/variant-plan.md",
                "sub_reports": integration_sub_reports,
            },
            "dataset_replay": {
                "label": "Dataset Replay",
                "status": "NOT_RUN",
                "report": None,
            },
            "video_generation": {
                "label": "Video Generation",
                "status": "NOT_RUN",
                "report": None,
            },
        }

    can_replay = bool(variant_plan.get("replayable"))
    blocking_findings = [
        dict(item)
        for item in (variant_plan.get("blocking_findings") or [])
        if isinstance(item, dict)
    ]
    replay_manifest: dict[str, Any] | None = None
    post_payload: dict[str, Any] | None = None
    video_manifest: dict[str, Any] | None = None

    # Stage 3 & Stage 4: Optional Dataset Replay (with output EXR check) and Video Generation
    if not can_replay:
        blocking_ids = ", ".join(
            str(b.get("check_id")) for b in blocking_findings if b.get("check_id")
        )
        reason_suffix = f" (blocking: {blocking_ids})" if blocking_ids else ""
        notes.append(
            f"Dataset Spec Check determined this dataset is not replayable (replayable=false{reason_suffix}); "
            "Dataset Replay and Video Generation were skipped while offline diagnostic artifacts were preserved."
        )
    elif not want_replay:
        rec_variants = (
            ((variant_plan.get("replay_recommendation") or {}).get("sequences") or {})
            .get(cfg.sequence, {})
            .get("recommended_variants")
            or []
        )
        rr = ((variant_plan.get("replayable_ranges") or {}).get(cfg.sequence)) or {}
        prefix_desc = (
            f" on replayable contiguous prefix of {rr.get('contiguous_prefix_steps')}/{rr.get('declared_steps')} steps (frames {rr.get('first_frame')}..{rr.get('last_frame')})"
            if isinstance(rr, dict) and rr.get("replayable") and rr.get("truncated")
            else ""
        )
        notes.append(
            f"Dataset Replay and Video Generation were skipped by default ({len(rec_variants)} candidate variant(s) planned{prefix_desc}). "
            f"After reviewing index.html and reports/variant-plan.md, run with --replay --output-dir {workspace_dir} to execute replay in place."
        )
    else:
        rr = ((variant_plan.get("replayable_ranges") or {}).get(cfg.sequence)) or {}
        if isinstance(rr, dict) and rr.get("replayable") and rr.get("truncated"):
            notes.append(
                f"Dataset Spec Check determined a replayable contiguous prefix of "
                f"{rr.get('contiguous_prefix_steps')}/{rr.get('declared_steps')} source steps "
                f"(frames {rr.get('first_frame')}..{rr.get('last_frame')}); replaying that prefix."
            )
        recommendation = variant_plan["replay_recommendation"]["sequences"].get(cfg.sequence)
        dataset_config, _ = read_dataset_config(dataset_root, sample=sample)
        variants = build_variants(
            batch_config_path=cfg.batch_config_path,
            validation_recommendation=recommendation,
            dataset_config=dataset_config,
        )
        replay_req = ReplayRequest(
            dataset_path=dataset_root,
            output_dir=workspace_dir,
            sample=sample,
            sequence=cfg.sequence,
            scale=cfg.scale,
            frames=cfg.frames,
            variants=variants,
            binary_path=cfg.binary_path,
            vk_emul_layer_path=cfg.vk_emul_layer_path,
            use_compute=cfg.use_compute,
            timeout_seconds=cfg.timeout_seconds,
            dry_run=cfg.dry_run_replay,
            validation_report_path=plan_json_path,
            dataset_config_merged=True,
        )
        replay_manifest = run_replay(
            replay_req,
            repo_root=repo_root,
            command_runner=command_runner,
        )
        replay_md_path = workspace_dir / "results" / "replay-summary.md"
        write_text_safely(
            replay_md_path,
            render_replay_markdown(replay_manifest, markdown_dir=replay_md_path.parent),
            dataset_root=dataset_root,
            label="replay-summary.md",
        )
        stages["dataset_replay"] = {
            "label": "Dataset Replay",
            "status": replay_manifest["status"],
            "report": "results/replay-summary.md",
        }

        manifest_path = workspace_dir / "results" / "replay-manifest.json"
        if not cfg.dry_run_replay:
            post_payload = validate_replay_manifest(manifest_path)
            post_json_path = reports_dir / "post-validation.json"
            post_md_path = reports_dir / "post-validation.md"
            write_text_safely(
                post_json_path,
                json.dumps(post_payload, indent=2, ensure_ascii=False) + "\n",
                dataset_root=dataset_root,
                label="post-validation.json",
            )
            write_text_safely(
                post_md_path,
                render_validator_markdown(post_payload, markdown_dir=reports_dir),
                dataset_root=dataset_root,
                label="post-validation.md",
            )
            combined_replay_status = (
                "FAIL"
                if replay_manifest["status"] == "FAIL" or post_payload["status"] == "FAIL"
                else "PASS"
            )
            stages["dataset_replay"] = {
                "label": "Dataset Replay",
                "status": combined_replay_status,
                "report": "results/replay-summary.md",
                "post_validation_report": "reports/post-validation.md",
            }

            # Stage 4: Individual variant MP4 generation (no comparison.mp4 grid; HTML report provides interactive compare)
            if not cfg.enable_video:
                notes.append("Per-variant MP4 encoding was skipped (--no-video).")
            elif post_payload.get("valid_variant_ids"):
                video_manifest = generate_videos_from_manifest(
                    manifest_path,
                    output_dir=workspace_dir / "videos",
                    fps=cfg.fps,
                    tonemap=cfg.video_tonemap,
                    comparison_grid=False,
                )
                vid_md_path = workspace_dir / "videos" / "video-summary.md"
                write_text_safely(
                    vid_md_path,
                    render_video_markdown(video_manifest, markdown_dir=vid_md_path.parent),
                    dataset_root=dataset_root,
                    label="video-summary.md",
                )
                stages["video_generation"] = {
                    "label": "Video Generation",
                    "status": video_manifest["status"],
                    "report": "videos/video-summary.md",
                }
            else:
                stages["video_generation"] = {
                    "label": "Video Generation",
                    "status": "FAIL",
                    "report": None,
                }
                notes.append("No variants passed post-replay EXR validation; Video Generation failed.")

    # Interactive HTML dashboard + top-level summary
    html_path = generate_workspace_html_report(workspace_dir)

    active_stage_statuses = [
        info["status"] for info in stages.values() if info["status"] != "NOT_RUN"
    ]
    overall_status = "FAIL" if any(s == "FAIL" for s in active_stage_statuses) else "PASS"

    seen_finding_keys: set[str] = set()
    unique_findings: list[dict[str, Any]] = []
    for rep_d in executed_report_dicts:
        for finding in rep_d.get("findings") or []:
            if not isinstance(finding, dict):
                continue
            fkey = json.dumps(finding, sort_keys=True, default=str)
            if fkey in seen_finding_keys:
                continue
            seen_finding_keys.add(fkey)
            unique_findings.append(finding)
    err_total, warn_total, _ = count_grouped_findings(unique_findings)

    if isinstance(post_payload, dict):
        post_findings: list[dict[str, Any]] = []
        for v_entry in post_payload.get("variants") or []:
            if not isinstance(v_entry, dict):
                continue
            v_findings = [f for f in (v_entry.get("findings") or []) if isinstance(f, dict)]
            if v_entry.get("status") == "FAIL" and not v_findings:
                err_total += 1
            post_findings.extend(v_findings)
        post_err, post_warn, _ = count_grouped_findings(post_findings)
        err_total += post_err
        warn_total += post_warn
    elif isinstance(replay_manifest, dict):
        err_total += sum(
            1 for v in (replay_manifest.get("variants") or [])
            if isinstance(v, dict) and v.get("status") == "FAIL"
        )

    summary_payload = {
        "schema_version": 1,
        "skill": skill_name,
        "dataset": str(dataset_root),
        "workspace": str(workspace_dir),
        "html_report": str(html_path),
        "sample": sample,
        "profile": profile,
        "sequence": cfg.sequence,
        "scale": scale_dir,
        "status": overall_status,
        "replayable": bool(variant_plan.get("replayable")),
        "blocking_findings": blocking_findings,
        "stages": stages,
        "notes": notes,
        "errors": err_total,
        "warnings": warn_total,
    }
    write_text_safely(
        workspace_dir / "summary.json",
        json.dumps(summary_payload, indent=2, ensure_ascii=False) + "\n",
        dataset_root=dataset_root,
        label="summary.json",
    )
    write_text_safely(
        workspace_dir / "summary.md",
        _render_single_summary_markdown(summary_payload),
        dataset_root=dataset_root,
        label="summary.md",
    )
    if (
        refresh_parent_batch
        and workspace_dir.parent != workspace_dir
        and _is_existing_batch_root(workspace_dir.parent)
    ):
        _refresh_batch_summary_files(workspace_dir.parent)
    return summary_payload


def _find_matching_batch_child(
    root_workspace: Path,
    dataset_root: Path,
    scale_dir: str,
    sequence: str,
) -> Path | None:
    for entry in sorted(root_workspace.iterdir(), key=lambda p: p.name):
        if not entry.is_dir() or entry.is_symlink():
            continue
        plan_path = entry / "reports" / "variant-plan.json"
        if not plan_path.is_file() or plan_path.is_symlink():
            continue
        try:
            plan = _load_json_object(plan_path, f"{entry.name}/reports/variant-plan.json")
        except IntegrationDebugError:
            continue
        if (
            str(Path(plan.get("dataset", "")).expanduser().resolve()) == str(dataset_root)
            and plan.get("scale") == scale_dir
            and _workspace_matches_sequence(entry, plan, sequence)
        ):
            return entry
    return None


def run_integration_debug(
    cfg: IntegrationDebugConfig,
    *,
    repo_root: Path | None = None,
    command_runner: Callable[..., Any] | None = None,
) -> dict[str, Any]:
    if not cfg.dataset_paths:
        raise IntegrationDebugError("At least one dataset_path is required.")
    if cfg.output_dir is not None and cfg.batch_root is not None:
        raise IntegrationDebugError("--output-dir and --batch-root are mutually exclusive.")

    try:
        explicit_scale_dir = normalize_scale_factor(cfg.scale)[0] if cfg.scale is not None else None
        resolved_datasets = [p.expanduser().resolve() for p in cfg.dataset_paths]
        for ds in resolved_datasets:
            if not ds.is_dir():
                raise IntegrationDebugError(f"Dataset directory does not exist: {ds}")

        per_dataset_scale = {
            ds: explicit_scale_dir or resolve_dataset_scale(ds, sequence=cfg.sequence)
            for ds in resolved_datasets
        }
        samples = {
            _resolve_dataset_profile(ds, cfg.technique, per_dataset_scale[ds], cfg.sequence)[0]
            for ds in resolved_datasets
        }
        if len(samples) > 1:
            top_skill = "integration-debug"
        elif cfg.technique in ("nss", "nfru"):
            top_skill = f"{cfg.technique}-integration-debug"
        elif len(samples) == 1:
            top_skill = f"{next(iter(samples))}-integration-debug"
        else:
            top_skill = "integration-debug"

        explicit_root = cfg.batch_root if cfg.batch_root is not None else cfg.output_dir
        root_workspace = create_skill_workspace(DEFAULT_WORKSPACE_PREFIX, explicit_root)
        if root_workspace.resolve() == AGENTS_OUTPUT_DIR.resolve():
            raise IntegrationDebugError(
                f"Workspace cannot be the root agents_output directory itself ({AGENTS_OUTPUT_DIR}); use a subdirectory."
            )
        for ds in resolved_datasets:
            ensure_outside_dataset(root_workspace, ds, label="--output-dir")
            if root_workspace in ds.parents:
                raise IntegrationDebugError(
                    f"Workspace ({root_workspace}) must not be a parent directory containing source dataset {ds}."
                )

        force_batch = cfg.batch_root is not None or cfg.output_dir is None
        reusing_batch_root = cfg.batch_root is not None or _is_existing_batch_root(root_workspace)
        if len(resolved_datasets) == 1 and not force_batch and not reusing_batch_root:
            return _run_single_dataset_debug(
                resolved_datasets[0],
                root_workspace,
                cfg,
                repo_root=repo_root,
                command_runner=command_runner,
                refresh_parent_batch=True,
            )

        root_workspace.mkdir(parents=True, exist_ok=True)
        used_slugs: set[str] = (
            {entry.name for entry in root_workspace.iterdir() if entry.is_dir()}
            if reusing_batch_root and root_workspace.exists()
            else set()
        )
        for ds in resolved_datasets:
            matched_child = (
                _find_matching_batch_child(root_workspace, ds, per_dataset_scale[ds], cfg.sequence)
                if reusing_batch_root
                else None
            )
            if matched_child is not None:
                child_ws = matched_child
            else:
                child_ws = resolve_dataset_workspace(
                    root_workspace,
                    ds,
                    sequence=cfg.sequence,
                    reuse_existing_dataset=False,
                    reserved_names=used_slugs,
                )
                used_slugs.add(child_ws.name)
            for other_ds in resolved_datasets:
                ensure_outside_dataset(child_ws, other_ds, label="--output-dir")
            _run_single_dataset_debug(
                ds,
                child_ws,
                cfg,
                repo_root=repo_root,
                command_runner=command_runner,
                refresh_parent_batch=False,
            )

        return _refresh_batch_summary_files(root_workspace, top_skill if not reusing_batch_root else None)
    except (
        ValidationError,
        VariantPlanError,
        ReplayError,
        VideoError,
        HtmlReportError,
        WorkspacePathError,
        OSError,
    ) as error:
        raise IntegrationDebugError(str(error)) from error
