# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

from .model import Finding, ValidationReport
from .nss_diagnostics import (
    DIAGNOSTIC_CHOICES,
    DiagnosticError,
    SUPPORTED_DIAGNOSTICS,
    SUPPORTED_DIAGNOSTIC_PROFILES,
    attach_nss_diagnostics,
    read_dataset_exposure_override,
    resolve_requested_diagnostics,
)
from .profiles import ProfileError, load_profile
from .resolution import analyze_motion_precision, evaluate_unjitter_stability
from .validator import (
    CHECK_MODES,
    JITTER_MODES,
    ValidationError,
    infer_dataset_profile,
    resolve_dataset_scale,
    validate_dataset,
    validate_replay_manifest,
)
from .variant_planner import VariantPlanError, build_variant_plan_from_reports

__all__ = [
    "CHECK_MODES",
    "DIAGNOSTIC_CHOICES",
    "DiagnosticError",
    "Finding",
    "JITTER_MODES",
    "ProfileError",
    "SUPPORTED_DIAGNOSTICS",
    "SUPPORTED_DIAGNOSTIC_PROFILES",
    "ValidationError",
    "ValidationReport",
    "VariantPlanError",
    "analyze_motion_precision",
    "attach_nss_diagnostics",
    "build_variant_plan_from_reports",
    "evaluate_unjitter_stability",
    "infer_dataset_profile",
    "load_profile",
    "read_dataset_exposure_override",
    "resolve_dataset_scale",
    "resolve_requested_diagnostics",
    "validate_dataset",
    "validate_replay_manifest",
]
