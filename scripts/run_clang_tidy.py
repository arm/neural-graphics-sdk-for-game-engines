#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT
"""Cross-platform clang-tidy static analysis runner for local and CI workflows.

Supports diff-scoped enforcement (--diff-base / --diff-head), explicit file
checks (--files), and full first-party repository scans (--all, optionally with
--audit). Fails closed (exit code 2) on missing tools, invalid configuration,
missing compilation database entries, invalid git diff ranges, or AST/compiler
diagnostics.
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import asdict, dataclass, field
from functools import lru_cache
import importlib.util
import json
import os
from pathlib import Path
import platform
import posixpath
import re
import shutil
import subprocess
import sys
import time
from types import MappingProxyType, ModuleType
from typing import Dict, Iterable, List, Optional, Sequence, Set, Tuple

_BUILD_PY_PATH = Path(__file__).resolve().parent.parent / "build.py"


@lru_cache(maxsize=1)
def _load_build_module() -> ModuleType:
    """Load the canonical SDK build helper module from build.py."""
    spec = importlib.util.spec_from_file_location("_ng_sdk_build", _BUILD_PY_PATH)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"Unable to load SDK build helper from {_BUILD_PY_PATH}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _resolve_build_dir_arg(
    repo_root: Path, candidate: str | Path, *, option_name: str = "--build-dir"
) -> Path:
    """Resolve a CMake build directory argument against repo_root."""
    raw_text = str(candidate) if candidate is not None else ""
    if not raw_text.strip():
        raise ValueError(f"{option_name} must not be empty.")
    raw_path = Path(raw_text)
    resolved = (raw_path if raw_path.is_absolute() else (repo_root / raw_path)).resolve()
    if resolved.exists() and not resolved.is_dir():
        raise ValueError(f"{option_name} points to an existing non-directory path: {resolved}")
    return resolved

EXIT_OK = 0
EXIT_FINDINGS = 1
EXIT_ERROR = 2

SOURCE_EXTENSIONS = (".c", ".cc", ".cpp", ".cxx")
HEADER_EXTENSIONS = (".h", ".hh", ".hpp", ".hxx", ".inl")
ALL_CXX_EXTENSIONS = SOURCE_EXTENSIONS + HEADER_EXTENSIONS

FIRST_PARTY_PREFIXES = (
    "ffx-api/include/ffx_api/",
    "ffx-api/src/",
    "sdk/include/FidelityFX/host/",
    "sdk/src/backends/shared/",
    "sdk/src/backends/vk/",
    "sdk/src/capture/",
    "sdk/src/components/",
    "sdk/src/shared/",
    "sdk/tools/capture/",
    "sdk/tools/ffx_model_parser/src/",
    "sdk/tools/ffx_shader_compiler/src/",
    "layer/",
    "unit_test/",
    "samples/src/",
    "samples/tests/",
)


def _posix_ere_escape(token: str) -> str:
    """Escape POSIX ERE / Python regex metacharacters without escaping '-'."""
    return re.sub(r"([.^$*+?{}\[\]\\|()])", r"\\\1", token)


def build_header_filter_regex(prefixes: Sequence[str] = FIRST_PARTY_PREFIXES) -> str:
    """Generate the canonical clang-tidy HeaderFilterRegex from FIRST_PARTY_PREFIXES."""
    sep = r"[/\\]"
    branches = [
        sep.join(_posix_ere_escape(part) for part in prefix.strip("/").split("/") if part)
        for prefix in prefixes
    ]
    return rf"(^|{sep})({'|'.join(branches)}){sep}"


DEFAULT_HEADER_FILTER_REGEX = build_header_filter_regex(FIRST_PARTY_PREFIXES)

DEFAULT_CONFIG_REL_PATH = ".clang-tidy"

CLANG_TIDY_CONFIG_SMOKE_PATHS = frozenset(
    {
        DEFAULT_CONFIG_REL_PATH,
        "scripts/run_clang_tidy.py",
    }
)

SHADER_RECIPE_SMOKE_TUS = MappingProxyType(
    {
        "sdk/include/FidelityFX/gpu/CMakeCompileShaders.txt": (
            "sdk/src/backends/shared/blob_accessors/ffx_frameinterpolation_shaderblobs.cpp",
            "sdk/src/backends/shared/blob_accessors/ffx_nss_shaderblobs.cpp",
            "sdk/src/backends/shared/blob_accessors/ffx_opticalflow_shaderblobs.cpp",
        ),
        "sdk/include/FidelityFX/gpu/frameinterpolation/CMakeCompileFrameinterpolationShaders.txt": (
            "sdk/src/backends/shared/blob_accessors/ffx_frameinterpolation_shaderblobs.cpp",
        ),
        "sdk/src/backends/vk/CMakeShadersArmFrameinterpolation.txt": (
            "sdk/src/backends/shared/blob_accessors/ffx_frameinterpolation_shaderblobs.cpp",
        ),
        "sdk/include/FidelityFX/gpu/nss/CMakeCompileNSSShaders.txt": (
            "sdk/src/backends/shared/blob_accessors/ffx_nss_shaderblobs.cpp",
        ),
        "sdk/src/backends/vk/CMakeShadersNSS.txt": (
            "sdk/src/backends/shared/blob_accessors/ffx_nss_shaderblobs.cpp",
        ),
        "sdk/include/FidelityFX/gpu/opticalflow/CMakeCompileOpticalflowShaders.txt": (
            "sdk/src/backends/shared/blob_accessors/ffx_opticalflow_shaderblobs.cpp",
        ),
        "sdk/src/backends/vk/CMakeShadersOpticalflow.txt": (
            "sdk/src/backends/shared/blob_accessors/ffx_opticalflow_shaderblobs.cpp",
        ),
    }
)

CLANG_TIDY_NON_RECIPE_BUILD_SMOKE_EXACT_PATHS = frozenset(
    {
        "build.py",
        "CMakeLists.txt",
        "samples/scripts/fetch_sample_dependencies.ps1",
        "samples/scripts/fetch_sample_dependencies.sh",
        "samples/third_party/CMakeLists.txt",
        "samples/third_party/manifest.tsv",
        "samples/third_party/sparse.tsv",
    }
)

CLANG_TIDY_BUILD_SMOKE_EXACT_PATHS = frozenset(
    {
        *CLANG_TIDY_NON_RECIPE_BUILD_SMOKE_EXACT_PATHS,
        *SHADER_RECIPE_SMOKE_TUS.keys(),
    }
)

CLANG_TIDY_BUILD_TREE_PREFIXES = (
    "ffx-api/",
    "sdk/",
    "layer/",
    "samples/",
    "unit_test/",
)

CLANG_TIDY_EXCLUDED_CMAKE_PATHS = frozenset(
    {
        "sdk/toolchain.cmake",
    }
)

EXCLUDED_SEGMENTS = (
    "/third_party/",
    "/libs/",
    "/CMakeFiles/",
    "/_deps/",
    "/vulkan-headers/",
    "/ffx_shaders/",
    "/ffx_graphs/",
    "/binary_store/",
    "/shaders/",
    "/data_graphs/",
)

GENERATED_SWAPCHAIN_HEADER_RE = re.compile(
    r"^sdk/src/backends/vk/FrameInterpolationSwapchain/FrameInterpolationSwapchain(?!VK)(?:.*)(?:PS|VS)\.h$"
)

HUNK_RE = re.compile(r"^@@ -\d+(?:,(?P<old_count>\d+))? \+(?P<start>\d+)(?:,(?P<count>\d+))? @@")
DIFF_FILE_RE = re.compile(r"^\+\+\+ b/(?P<path>[^\t\r\n]+)(?:\t.*)?$")

DIAG_HEADER_RE = re.compile(
    r"^(?P<file>(?:[A-Za-z]:)?[^:\r\n]+):(?P<line>\d+):(?P<col>\d+):\s+"
    r"(?P<severity>fatal error|error|warning|note):\s+"
    r"(?P<message>.*?)(?:\s+\[(?P<check>[^\]]+)\])?$"
)
DRIVER_ERROR_RE = re.compile(
    r"^(?:YAML:\d+:\d+:\s+)?(?P<severity>fatal error|error|Error):\s+(?P<message>.+)$"
)
INCLUDE_RE = re.compile(r'^\s*#\s*include\s+(?P<delim>[<"])(?P<inc>[^>"]+)[>"]')
COMMAND_TOKEN_RE = re.compile(r'(?:[^\s"\']+|"[^"]*"|\'[^\']*\')+')


@dataclass(frozen=True)
class Diagnostic:
    """Single parsed clang-tidy warning or compiler/AST error."""

    file: str
    line: int
    column: int
    severity: str
    check: str
    message: str
    context_lines: Tuple[str, ...] = ()

    def dedup_key(self) -> Tuple[str, int, int, str, str, str]:
        return (self.file, self.line, self.column, self.severity, self.check, self.message)

    def format_human(self) -> str:
        suffix = f" [{self.check}]" if self.check else ""
        header = f"{self.file}:{self.line}:{self.column}: {self.severity}: {self.message}{suffix}"
        if not self.context_lines:
            return header
        return "\n".join((header, *self.context_lines))


@dataclass
class TuRunResult:
    """Outcome of running clang-tidy on one translation unit."""

    tu_rel_path: str
    build_dir: str
    returncode: int
    diagnostics: List[Diagnostic] = field(default_factory=list)
    driver_errors: List[str] = field(default_factory=list)
    elapsed_sec: float = 0.0


def normalize_rel_path(path: Path, repo_root: Path) -> Optional[str]:
    """Return POSIX repo-relative path if inside repo_root, else None."""
    try:
        resolved = path.resolve()
        root_resolved = repo_root.resolve()
        rel = resolved.relative_to(root_resolved)
    except (OSError, ValueError):
        return None
    return rel.as_posix()


def normalize_rel_str(rel_path: str) -> str:
    """Normalize a string path into clean POSIX repo-relative form."""
    cleaned = rel_path.strip().replace("\\", "/")
    while cleaned.startswith("./"):
        cleaned = cleaned[2:]
    return cleaned


def is_first_party_path(rel_path: str, *, allow_headers: bool = True) -> bool:
    """Return True when rel_path is an in-scope first-party C/C++ file."""
    norm = normalize_rel_str(rel_path)
    if not norm:
        return False
    allowed_exts = ALL_CXX_EXTENSIONS if allow_headers else SOURCE_EXTENSIONS
    if not norm.lower().endswith(allowed_exts):
        return False
    padded = f"/{norm}"
    if any(seg in padded for seg in EXCLUDED_SEGMENTS):
        return False
    if GENERATED_SWAPCHAIN_HEADER_RE.match(norm):
        return False
    return any(norm.startswith(prefix) for prefix in FIRST_PARTY_PREFIXES)


def is_clang_tidy_smoke_trigger_path(rel_path: str) -> bool:
    """Return True when rel_path affects clang-tidy config, runner, or compile-DB generation."""
    norm = normalize_rel_str(rel_path)
    if not norm or norm in CLANG_TIDY_EXCLUDED_CMAKE_PATHS:
        return False
    if norm in CLANG_TIDY_CONFIG_SMOKE_PATHS or norm in CLANG_TIDY_BUILD_SMOKE_EXACT_PATHS:
        return True
    padded = f"/{norm}"
    if any(seg in padded for seg in EXCLUDED_SEGMENTS) or "/toolchain/" in padded:
        return False
    if not any(norm.startswith(prefix) for prefix in CLANG_TIDY_BUILD_TREE_PREFIXES):
        return False
    return norm.endswith("/CMakeLists.txt") or norm.lower().endswith(".cmake")


def is_clang_tidy_dispatch_path(rel_path: str) -> bool:
    """Single authoritative CI dispatch predicate for scheduling check-clang-tidy."""
    return is_first_party_path(rel_path, allow_headers=True) or is_clang_tidy_smoke_trigger_path(rel_path)


def is_header_path(rel_path: str) -> bool:
    return normalize_rel_str(rel_path).lower().endswith(HEADER_EXTENSIONS)


def is_tools_path(rel_path: str) -> bool:
    return normalize_rel_str(rel_path).startswith("sdk/tools/")


def _windows_tool_candidates(kind: str) -> List[Path]:
    """Fallback installation paths on Windows when tools are not on PATH."""
    if os.name != "nt":
        return []
    program_files = Path(os.environ.get("ProgramFiles", r"C:\Program Files"))
    candidates: List[Path] = []
    if kind == "clang-tidy":
        candidates.append(program_files / "LLVM" / "bin" / "clang-tidy.exe")
        vs_root = program_files / "Microsoft Visual Studio"
        if vs_root.is_dir():
            for exe in sorted(vs_root.glob("*/*/VC/Tools/Llvm/x64/bin/clang-tidy.exe"), reverse=True):
                candidates.append(exe)
    elif kind == "clang":
        candidates.append(program_files / "LLVM" / "bin" / "clang.exe")
        vs_root = program_files / "Microsoft Visual Studio"
        if vs_root.is_dir():
            for exe in sorted(vs_root.glob("*/*/VC/Tools/Llvm/x64/bin/clang.exe"), reverse=True):
                candidates.append(exe)
    elif kind == "clang++":
        candidates.append(program_files / "LLVM" / "bin" / "clang++.exe")
        vs_root = program_files / "Microsoft Visual Studio"
        if vs_root.is_dir():
            for exe in sorted(vs_root.glob("*/*/VC/Tools/Llvm/x64/bin/clang++.exe"), reverse=True):
                candidates.append(exe)
    elif kind == "cmake":
        candidates.append(program_files / "CMake" / "bin" / "cmake.exe")
        vs_root = program_files / "Microsoft Visual Studio"
        if vs_root.is_dir():
            for exe in sorted(
                vs_root.glob("*/*/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe"),
                reverse=True,
            ):
                candidates.append(exe)
    elif kind == "ninja":
        vs_root = program_files / "Microsoft Visual Studio"
        if vs_root.is_dir():
            for exe in sorted(
                vs_root.glob("*/*/Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja/ninja.exe"),
                reverse=True,
            ):
                candidates.append(exe)
    return [c for c in candidates if c.is_file()]


def find_clang_tidy_binary(explicit: Optional[str]) -> Optional[str]:
    """Locate clang-tidy executable, honoring explicit flag or CLANG_TIDY_BINARY."""
    requested = explicit or os.environ.get("CLANG_TIDY_BINARY")
    if requested:
        found = shutil.which(requested)
        if found:
            return found
        req_path = Path(requested)
        if req_path.is_file():
            return str(req_path.resolve())
        return None

    for name in ("clang-tidy-18", "clang-tidy-19", "clang-tidy-20", "clang-tidy"):
        found = shutil.which(name)
        if found:
            return found

    win_candidates = _windows_tool_candidates("clang-tidy")
    if win_candidates:
        return str(win_candidates[0])
    return None


def _cmake_supports_minimum_version(cmake_bin: str) -> bool:
    try:
        proc = subprocess.run(
            [cmake_bin, "--version"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=False,
            timeout=15,
        )
    except OSError:
        return False
    if proc.returncode != 0:
        return False
    match = re.search(r"cmake version (\d+)\.(\d+)", proc.stdout)
    if not match:
        return False
    major, minor = int(match.group(1)), int(match.group(2))
    return (major, minor) >= (3, 23)


def find_cmake_binary() -> Optional[str]:
    found = shutil.which("cmake")
    if found and _cmake_supports_minimum_version(found):
        return found
    for candidate in _windows_tool_candidates("cmake"):
        if _cmake_supports_minimum_version(str(candidate)):
            return str(candidate)
    return None


def find_ninja_binary() -> Optional[str]:
    found = shutil.which("ninja") or shutil.which("ninja-build")
    if found:
        return found
    candidates = _windows_tool_candidates("ninja")
    return str(candidates[0]) if candidates else None


def find_clang_compilers(clang_tidy_bin: str) -> Tuple[Optional[str], Optional[str]]:
    """Find matching clang and clang++ compilers near clang-tidy when available."""
    tidy_path = Path(clang_tidy_bin)
    suffix = ""
    match = re.search(r"(-\d+)$", tidy_path.stem)
    if match:
        suffix = match.group(1)

    exe_ext = ".exe" if os.name == "nt" else ""
    sibling_c = tidy_path.parent / f"clang{suffix}{exe_ext}"
    sibling_cxx = tidy_path.parent / f"clang++{suffix}{exe_ext}"
    if sibling_c.is_file() and sibling_cxx.is_file():
        return str(sibling_c), str(sibling_cxx)

    c_names = [f"clang{suffix}", "clang-18", "clang-19", "clang"] if suffix else ["clang-18", "clang-19", "clang"]
    cxx_names = (
        [f"clang++{suffix}", "clang++-18", "clang++-19", "clang++"]
        if suffix
        else ["clang++-18", "clang++-19", "clang++"]
    )
    c_bin = next((shutil.which(n) for n in c_names if shutil.which(n)), None)
    cxx_bin = next((shutil.which(n) for n in cxx_names if shutil.which(n)), None)
    if c_bin and cxx_bin:
        return c_bin, cxx_bin

    win_c = _windows_tool_candidates("clang")
    win_cxx = _windows_tool_candidates("clang++")
    if win_c and win_cxx:
        return str(win_c[0]), str(win_cxx[0])
    return None, None


def extract_config_header_filter_regex(config_file: Path) -> Optional[str]:
    """Extract the scalar HeaderFilterRegex value from a .clang-tidy YAML file."""
    try:
        lines = config_file.read_text(encoding="utf-8").splitlines()
    except OSError:
        return None
    for raw_line in lines:
        stripped = raw_line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        match = re.match(r"^HeaderFilterRegex\s*:\s*(.+?)\s*$", stripped)
        if not match:
            continue
        value = match.group(1)
        if len(value) >= 2 and value[0] == "'" and value[-1] == "'":
            return value[1:-1].replace("''", "'")
        if len(value) >= 2 and value[0] == '"' and value[-1] == '"':
            return value[1:-1]
        return value
    return None


def validate_config_header_filter(
    config_file: Path,
    expected_regex: str = DEFAULT_HEADER_FILTER_REGEX,
) -> Optional[str]:
    """Ensure a .clang-tidy HeaderFilterRegex matches the canonical FIRST_PARTY_PREFIXES policy."""
    actual = extract_config_header_filter_regex(config_file)
    if actual is None:
        return (
            f"Missing HeaderFilterRegex in {config_file}; expected canonical pattern "
            f"derived from FIRST_PARTY_PREFIXES: '{expected_regex}'"
        )
    if actual != expected_regex:
        return (
            f"HeaderFilterRegex in {config_file} does not match FIRST_PARTY_PREFIXES in scripts/run_clang_tidy.py.\n"
            f"  actual:   '{actual}'\n"
            f"  expected: '{expected_regex}'"
        )
    return None


def check_tool_and_config(
    clang_tidy_bin: str,
    config_file: Path,
    *,
    enforce_header_filter_parity: Optional[bool] = None,
) -> Tuple[bool, str, str]:
    """Verify clang-tidy runs and .clang-tidy passes --verify-config and scope parity."""
    if not config_file.is_file():
        return False, "", f"Missing clang-tidy configuration file: {config_file}"

    if enforce_header_filter_parity is None:
        default_cfg = (Path(__file__).resolve().parent.parent / DEFAULT_CONFIG_REL_PATH).resolve()
        enforce_header_filter_parity = config_file.resolve() == default_cfg

    if enforce_header_filter_parity:
        parity_err = validate_config_header_filter(config_file)
        if parity_err:
            return False, "", parity_err

    try:
        ver_proc = subprocess.run(
            [clang_tidy_bin, "--version"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=False,
            timeout=30,
        )
    except OSError as exc:
        return False, "", f"Failed to execute {clang_tidy_bin}: {exc}"

    if ver_proc.returncode != 0:
        detail = (ver_proc.stderr or ver_proc.stdout or "").strip()
        return False, "", f"clang-tidy --version failed (exit {ver_proc.returncode}): {detail}"

    version_text = " ".join(line.strip() for line in (ver_proc.stdout or "").splitlines() if line.strip())

    try:
        cfg_proc = subprocess.run(
            [clang_tidy_bin, f"--config-file={config_file}", "--verify-config"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=False,
            timeout=30,
        )
    except OSError as exc:
        return False, version_text, f"Failed to verify config {config_file}: {exc}"

    if cfg_proc.returncode != 0:
        detail = "\n".join(part.strip() for part in (cfg_proc.stdout or "", cfg_proc.stderr or "") if part.strip())
        return False, version_text, f"Invalid .clang-tidy configuration ({config_file}):\n{detail}"

    return True, version_text, ""


def _required_sample_dependency_paths(repo_root: Path) -> Optional[Tuple[str, ...]]:
    """Return non-asset dependency directory paths declared in samples/third_party/manifest.tsv."""
    manifest_path = repo_root / "samples" / "third_party" / "manifest.tsv"
    if not manifest_path.is_file():
        return None

    try:
        rows = manifest_path.read_text(encoding="utf-8").splitlines()
    except OSError:
        return None

    required: List[str] = []
    for raw_row in rows:
        if not raw_row.strip():
            continue
        rel_raw = raw_row.split("\t", 1)[0].strip()
        if not rel_raw or rel_raw == "path":
            continue
        norm_rel = normalize_rel_str(rel_raw)
        if (
            not norm_rel
            or norm_rel.startswith("/")
            or Path(rel_raw).is_absolute()
            or ".." in norm_rel.split("/")
        ):
            return None
        # fetch_sample_dependencies skips samples/assets and configure_compile_db creates
        # a temporary placeholder directory when samples/assets is absent.
        if norm_rel == "samples/assets":
            continue
        required.append(norm_rel)

    return tuple(required) if required else None


def _sample_dependencies_ready(repo_root: Path) -> bool:
    if not (repo_root / "samples" / "CMakeLists.txt").is_file():
        return False
    required_paths = _required_sample_dependency_paths(repo_root)
    if not required_paths:
        return False
    for rel_path in required_paths:
        dep_dir = repo_root / rel_path
        if not dep_dir.is_dir():
            return False
        try:
            has_checked_out_entry = any(entry.name != ".git" for entry in dep_dir.iterdir())
        except OSError:
            return False
        if not has_checked_out_entry:
            return False
    return True


def _capture_tool_dependencies_ready(repo_root: Path) -> bool:
    has_capture_tool = (repo_root / "sdk" / "tools" / "capture" / "CMakeLists.txt").is_file()
    if not has_capture_tool:
        return True
    return (repo_root / "samples" / "third_party" / "tinygltf" / "json.hpp").is_file()


def _tools_dependencies_ready(repo_root: Path) -> bool:
    return (
        (repo_root / "sdk" / "tools" / "ffx_shader_compiler" / "CMakeLists.txt").is_file()
        and (repo_root / "sdk" / "tools" / "ffx_shader_compiler" / "libs" / "SPIRV-Cross" / "CMakeLists.txt").is_file()
        and _capture_tool_dependencies_ready(repo_root)
    )


def _detect_host_backend(
    system_name: Optional[str] = None,
    machine_name: Optional[str] = None,
) -> Tuple[Optional[str], str]:
    """Select the native FFX_API_BACKEND matching the host OS and CPU architecture."""
    system = (system_name if system_name is not None else platform.system()).strip().lower()
    machine = (machine_name if machine_name is not None else platform.machine()).strip().lower()
    if system == "windows" and machine in {"x86_64", "amd64"}:
        return "vk_windows_x64", ""
    if system == "linux":
        if machine in {"x86_64", "amd64"}:
            return "vk_linux_x64", ""
        if machine in {"aarch64", "arm64"}:
            return "vk_linux_arm", ""
    return (
        None,
        f"Unsupported host '{system}/{machine}' for native CMake configuration "
        "(supported: Windows x64, Linux x64, Linux AArch64).",
    )


def _sample_dependency_fetch_spec(
    repo_root: Optional[Path] = None,
    os_name: Optional[str] = None,
) -> Tuple[Optional[Path], List[str]]:
    """Return (script_path, command_argv) for fetching non-asset sample source dependencies."""
    effective_os = os.name if os_name is None else os_name
    if effective_os == "nt":
        rel_script = r"samples\scripts\fetch_sample_dependencies.ps1"
        script_path = (repo_root / "samples" / "scripts" / "fetch_sample_dependencies.ps1") if repo_root else None
        script_arg = str(script_path) if script_path is not None else rel_script
        return script_path, [
            "powershell",
            "-NoProfile",
            "-ExecutionPolicy",
            "Bypass",
            "-File",
            script_arg,
            "-SkipAssets",
        ]

    rel_script = "samples/scripts/fetch_sample_dependencies.sh"
    script_path = (repo_root / "samples" / "scripts" / "fetch_sample_dependencies.sh") if repo_root else None
    script_arg = str(script_path) if script_path is not None else rel_script
    return script_path, ["bash", script_arg, "--skip-assets"]


def _sample_dependency_fetch_hint(os_name: Optional[str] = None) -> str:
    _, cmd = _sample_dependency_fetch_spec(None, os_name=os_name)
    return " ".join(cmd)


def fetch_sample_dependencies(repo_root: Path, os_name: Optional[str] = None) -> Optional[str]:
    """Fetch third-party sample dependencies required by samples/ or sdk/tools/capture/."""
    script_path, cmd = _sample_dependency_fetch_spec(repo_root, os_name=os_name)
    if script_path is None or not script_path.is_file():
        return f"Sample dependency fetch script was not found: {script_path}"

    try:
        proc = subprocess.run(
            cmd,
            cwd=repo_root,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=False,
        )
    except OSError as exc:
        return f"Failed to execute sample dependency fetch script {script_path}: {exc}"

    if proc.returncode != 0:
        detail = "\n".join(p.strip() for p in (proc.stdout or "", proc.stderr or "") if p.strip())
        return f"Sample dependency fetch failed (exit {proc.returncode}):\n{detail}"
    return None


def _missing_all_mode_dependencies(repo_root: Path) -> Optional[str]:
    """Ensure full-repository --all --configure never silently omits present targets."""
    has_samples_tree = (repo_root / "samples" / "CMakeLists.txt").is_file()
    has_tools_tree = (repo_root / "sdk" / "tools" / "ffx_shader_compiler" / "CMakeLists.txt").is_file()
    missing_parts: List[str] = []
    if has_samples_tree and not _sample_dependencies_ready(repo_root):
        missing_parts.append("samples/ (missing samples/third_party dependencies)")
    if has_tools_tree and not _tools_dependencies_ready(repo_root):
        missing_parts.append("sdk/tools/ (missing SPIRV-Cross or samples/third_party/tinygltf/json.hpp dependencies)")
    if not missing_parts:
        return None
    fetch_hint = _sample_dependency_fetch_hint()
    return (
        "Full-repository --all --configure cannot proceed because required target dependencies are missing for: "
        + ", ".join(missing_parts)
        + f". Run `{fetch_hint}` first or pass --fetch-sample-deps so all first-party translation units are configured."
    )


def _missing_scoped_sample_dependencies(
    repo_root: Path,
    *,
    needs_samples_targets: bool,
    needs_capture_tool_targets: bool,
) -> Optional[str]:
    """Fail closed when scoped --configure requires sample third-party dependencies that are absent."""
    missing_parts: List[str] = []
    if needs_samples_targets and not _sample_dependencies_ready(repo_root):
        missing_parts.append("samples/ (missing samples/third_party dependencies)")
    if needs_capture_tool_targets and not _capture_tool_dependencies_ready(repo_root):
        missing_parts.append("sdk/tools/capture/ (missing samples/third_party/tinygltf/json.hpp)")
    if not missing_parts:
        return None
    fetch_hint = _sample_dependency_fetch_hint()
    return (
        "Scoped --configure cannot proceed because required sample third-party dependencies are missing for: "
        + ", ".join(missing_parts)
        + f". Run `{fetch_hint}` first or pass --fetch-sample-deps."
    )


def _discover_first_party_sources(repo_root: Path, *, include_tools: bool = True) -> Set[str]:
    """Enumerate all first-party C/C++ translation units present on disk."""
    discovered: Set[str] = set()
    scan_roots = ("ffx-api", "sdk", "layer", "samples", "unit_test")
    pruned_dir_names = {seg.strip("/") for seg in EXCLUDED_SEGMENTS if seg.strip("/")}

    for top_name in scan_roots:
        top_dir = repo_root / top_name
        if not top_dir.is_dir():
            continue
        for current_root, dirnames, filenames in os.walk(top_dir):
            rel_dir = normalize_rel_str(os.path.relpath(current_root, repo_root))
            padded_dir = f"/{rel_dir}/"
            if any(seg in padded_dir for seg in EXCLUDED_SEGMENTS):
                dirnames[:] = []
                continue
            dirnames[:] = [d for d in dirnames if d not in pruned_dir_names]
            for filename in filenames:
                rel_file = f"{rel_dir}/{filename}" if rel_dir else filename
                if not is_first_party_path(rel_file, allow_headers=False):
                    continue
                if not include_tools and is_tools_path(rel_file):
                    continue
                discovered.add(rel_file)
    return discovered


def _check_all_mode_target_coverage(
    repo_root: Path,
    tu_map: Dict[str, Tuple[Path, Path]],
    *,
    include_tools: bool = True,
) -> Optional[str]:
    """Verify that --all compilation databases cover every present first-party target tree and source TU."""
    expected_trees: List[Tuple[Path, str]] = [
        (repo_root / "ffx-api" / "CMakeLists.txt", "ffx-api/"),
        (repo_root / "sdk" / "CMakeLists.txt", "sdk/src/"),
        (repo_root / "layer" / "CMakeLists.txt", "layer/"),
        (repo_root / "unit_test" / "CMakeLists.txt", "unit_test/"),
        (repo_root / "samples" / "CMakeLists.txt", "samples/"),
    ]
    if include_tools:
        expected_trees.extend(
            [
                (repo_root / "sdk" / "tools" / "capture" / "CMakeLists.txt", "sdk/tools/capture/"),
                (
                    repo_root / "sdk" / "tools" / "ffx_model_parser" / "CMakeLists.txt",
                    "sdk/tools/ffx_model_parser/src/",
                ),
                (
                    repo_root / "sdk" / "tools" / "ffx_shader_compiler" / "CMakeLists.txt",
                    "sdk/tools/ffx_shader_compiler/src/",
                ),
            ]
        )

    missing_prefixes = [
        prefix
        for marker, prefix in expected_trees
        if marker.is_file() and not any(tu.startswith(prefix) for tu in tu_map)
    ]
    if missing_prefixes:
        return (
            "Full-repository --all analysis is missing compilation database entries for present first-party target "
            "tree(s): "
            + ", ".join(missing_prefixes)
            + ". Fetch sample dependencies and run with --configure, or supply complete compilation databases via -p / --extra-build-dir."
        )

    missing_sources = sorted(_discover_first_party_sources(repo_root, include_tools=include_tools) - set(tu_map.keys()))
    if missing_sources:
        preview = ", ".join(missing_sources[:10])
        if len(missing_sources) > 10:
            preview += f", ... (+{len(missing_sources) - 10} more)"
        return (
            "Full-repository --all analysis is missing compilation database entries for first-party source file(s): "
            f"{preview}. Re-run with --configure to refresh CMake compilation databases, or supply complete compilation "
            "databases via -p / --extra-build-dir."
        )
    return None


def configure_compile_db(
    repo_root: Path,
    build_dir: Path,
    clang_tidy_bin: str,
    *,
    tools_only: bool = False,
    samples_only: bool = False,
) -> Optional[str]:
    """Configure a Ninja compilation database and generate required shader headers."""
    if tools_only and samples_only:
        return "tools_only and samples_only cannot both be True when configuring a compilation database."
    try:
        build_dir = _resolve_build_dir_arg(repo_root, build_dir, option_name="--build-dir")
    except ValueError as exc:
        return str(exc)

    cmake_bin = find_cmake_binary()
    if not cmake_bin:
        return "CMake (>= 3.23) was not found; cannot --configure compilation database."
    ninja_bin = find_ninja_binary()
    if not ninja_bin:
        return "Ninja was not found; install ninja-build or pass a preconfigured -p <build_dir>."

    backend, backend_err = _detect_host_backend()
    if backend_err or not backend:
        return f"{backend_err} Alternatively, pass a preconfigured -p <build_dir>."

    c_compiler, cxx_compiler = find_clang_compilers(clang_tidy_bin)

    env = os.environ.copy()
    extra_path_entries = [str(Path(cmake_bin).parent), str(Path(ninja_bin).parent)]
    if c_compiler:
        extra_path_entries.append(str(Path(c_compiler).parent))
    env["PATH"] = os.pathsep.join(extra_path_entries + [env.get("PATH", "")])

    build_dir.mkdir(parents=True, exist_ok=True)
    analysis_cmake_args: List[str] = [
        f"-DCMAKE_MAKE_PROGRAM={ninja_bin}",
        "-DFFX_AUTO_COMPILE_SHADERS=ON",
    ]
    if c_compiler and cxx_compiler:
        analysis_cmake_args.extend([f"-DCMAKE_C_COMPILER={c_compiler}", f"-DCMAKE_CXX_COMPILER={cxx_compiler}"])

    has_samples = False
    if tools_only:
        has_capture_tool_deps = _capture_tool_dependencies_ready(repo_root)
        analysis_cmake_args.extend(
            [
                "-DBUILD_TOOLS=ON",
                f"-DFFX_CAPTURE_ENABLED={'ON' if has_capture_tool_deps else 'OFF'}",
                "-DFFX_BUILD_NGLAYER=OFF",
                "-DUNIT_TEST=OFF",
            ]
        )
    elif samples_only:
        if not _sample_dependencies_ready(repo_root):
            fetch_hint = _sample_dependency_fetch_hint()
            return (
                "Cannot configure samples compilation database because samples/third_party dependencies are "
                f"incomplete. Run `{fetch_hint}` first or pass --fetch-sample-deps."
            )
        has_samples = True
        analysis_cmake_args.extend(
            [
                "-DBUILD_TOOLS=OFF",
                "-DFFX_BUILD_NGLAYER=OFF",
                "-DFFX_CAPTURE_ENABLED=ON",
                "-DUNIT_TEST=OFF",
            ]
        )
    else:
        has_unit_tests = (repo_root / "unit_test" / "CMakeLists.txt").is_file()
        has_layer = (repo_root / "layer" / "CMakeLists.txt").is_file()
        analysis_cmake_args.extend(
            [
                "-DBUILD_TOOLS=OFF",
                f"-DFFX_BUILD_NGLAYER={'ON' if has_layer else 'OFF'}",
                "-DFFX_CAPTURE_ENABLED=ON",
                f"-DUNIT_TEST={'ON' if has_unit_tests else 'OFF'}",
            ]
        )

    try:
        cmd = _load_build_module().build_cmake_configure_command(
            repo_root,
            build_dir,
            backend,
            "Release",
            cmake_executable=cmake_bin,
            include_source_dir=True,
            build_samples=samples_only,
            export_compile_commands=True,
            cmake_args=analysis_cmake_args,
            use_cross_toolchain=False,
        )
    except ValueError as exc:
        return str(exc)

    samples_assets = repo_root / "samples" / "assets"
    created_placeholder_assets = False
    if samples_only and has_samples and not samples_assets.exists():
        samples_assets.mkdir(parents=True, exist_ok=True)
        created_placeholder_assets = True

    try:
        cfg_proc = subprocess.run(
            cmd,
            cwd=repo_root,
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=False,
        )
        if cfg_proc.returncode != 0:
            detail = "\n".join(p.strip() for p in (cfg_proc.stdout or "", cfg_proc.stderr or "") if p.strip())
            return f"CMake configure failed for {build_dir} (exit {cfg_proc.returncode}):\n{detail}"

        if not tools_only and not samples_only:
            gen_proc = subprocess.run(
                [cmake_bin, "--build", str(build_dir), "--target", "ffx_shader_permutations_vk"],
                cwd=repo_root,
                env=env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                check=False,
            )
            if gen_proc.returncode != 0:
                detail = "\n".join(p.strip() for p in (gen_proc.stdout or "", gen_proc.stderr or "") if p.strip())
                return (
                    f"Failed to generate shader/graph permutation headers in {build_dir} "
                    f"(exit {gen_proc.returncode}):\n{detail}"
                )
    finally:
        if created_placeholder_assets:
            try:
                samples_assets.rmdir()
            except OSError:
                pass

    return None


def ensure_generated_headers(repo_root: Path, build_dir: Path) -> Optional[str]:
    """Ensure ffx_shaders/ and ffx_graphs/ exist in build_dir if Ninja/Make build files exist."""
    shaders_dir = build_dir / "ffx_shaders"
    graphs_dir = build_dir / "ffx_graphs"
    if shaders_dir.is_dir() and graphs_dir.is_dir():
        if any(shaders_dir.iterdir()) and any(graphs_dir.iterdir()):
            return None

    if not ((build_dir / "build.ninja").is_file() or (build_dir / "Makefile").is_file()):
        return None

    cmake_bin = find_cmake_binary()
    if not cmake_bin:
        return None

    env = os.environ.copy()
    ninja_bin = find_ninja_binary()
    extra = [str(Path(cmake_bin).parent)]
    if ninja_bin:
        extra.append(str(Path(ninja_bin).parent))
    env["PATH"] = os.pathsep.join(extra + [env.get("PATH", "")])

    proc = subprocess.run(
        [cmake_bin, "--build", str(build_dir), "--target", "ffx_shader_permutations_vk"],
        cwd=repo_root,
        env=env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        check=False,
    )
    if proc.returncode != 0:
        detail = "\n".join(p.strip() for p in (proc.stdout or "", proc.stderr or "") if p.strip())
        return f"Failed to build ffx_shader_permutations_vk in {build_dir}:\n{detail}"
    return None


def load_compile_databases(
    repo_root: Path,
    build_dirs: Sequence[Path],
) -> Tuple[Optional[Dict[str, Tuple[Path, Path]]], Optional[str]]:
    """Load compile_commands.json files into {tu_rel_path: (tu_abs_path, owning_build_dir)}."""
    tu_map: Dict[str, Tuple[Path, Path]] = {}
    for build_dir in build_dirs:
        db_file = build_dir / "compile_commands.json"
        if not db_file.is_file():
            return None, f"Missing compile_commands.json in build directory: {build_dir}"
        try:
            entries = json.loads(db_file.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            return None, f"Invalid compile_commands.json in {build_dir}: {exc}"
        if not isinstance(entries, list) or not entries:
            return None, f"Empty or malformed compile_commands.json in {build_dir}"

        for idx, entry in enumerate(entries):
            if not isinstance(entry, dict):
                return (
                    None,
                    f"Malformed entry #{idx} in compile_commands.json in {build_dir}: expected JSON object.",
                )
            raw_file_val = entry.get("file")
            if not isinstance(raw_file_val, str) or not raw_file_val.strip() or "\x00" in raw_file_val:
                return (
                    None,
                    f"Malformed entry #{idx} in compile_commands.json in {build_dir}: "
                    "'file' must be a non-empty string.",
                )
            raw_dir_val = entry.get("directory")
            if raw_dir_val is not None and (
                not isinstance(raw_dir_val, str) or not raw_dir_val.strip() or "\x00" in raw_dir_val
            ):
                return (
                    None,
                    f"Malformed entry #{idx} in compile_commands.json in {build_dir}: "
                    "'directory' must be a non-empty string when provided.",
                )
            try:
                raw_file = Path(raw_file_val)
                if not raw_file.is_absolute():
                    base_dir = Path(raw_dir_val) if raw_dir_val is not None else build_dir
                    raw_file = base_dir / raw_file
                resolved_file = raw_file.resolve()
                resolved_build_dir = build_dir.resolve()
            except (OSError, ValueError) as exc:
                return (
                    None,
                    f"Invalid path in entry #{idx} of compile_commands.json in {build_dir}: {exc}",
                )
            rel = normalize_rel_path(resolved_file, repo_root)
            if rel and is_first_party_path(rel, allow_headers=False):
                tu_map.setdefault(rel, (resolved_file, resolved_build_dir))

    if not tu_map:
        return None, "No first-party translation units found in compile_commands.json."
    return tu_map, None


def parse_unified_diff_added_lines(diff_text: str) -> Dict[str, Set[int]]:
    """Parse `git diff --unified=0` output into {repo_rel_path: {added_or_modified_line_numbers}}."""
    changed_lines: Dict[str, Set[int]] = {}
    current_file: Optional[str] = None
    current_file_deleted = False
    pending_old = 0
    pending_new = 0

    for raw_line in diff_text.splitlines():
        if pending_old > 0 or pending_new > 0:
            if raw_line.startswith("\\"):
                continue
            if raw_line.startswith("-"):
                if pending_old == 0:
                    raise ValueError(f"Unexpected removed line in diff hunk: {raw_line}")
                pending_old -= 1
                continue
            if raw_line.startswith("+"):
                if pending_new == 0:
                    raise ValueError(f"Unexpected added line in diff hunk: {raw_line}")
                pending_new -= 1
                continue
            if raw_line.startswith(" "):
                if pending_old == 0 or pending_new == 0:
                    raise ValueError(f"Unexpected context line in diff hunk: {raw_line}")
                pending_old -= 1
                pending_new -= 1
                continue
            raise ValueError(f"Unexpected line inside active diff hunk: {raw_line}")

        if raw_line.startswith("diff --git "):
            current_file = None
            current_file_deleted = False
            continue

        if raw_line.startswith("+++ "):
            if raw_line.strip() == "+++ /dev/null":
                current_file = None
                current_file_deleted = True
                continue
            file_match = DIFF_FILE_RE.match(raw_line)
            if not file_match:
                raise ValueError(f"Unparseable diff file header: {raw_line}")
            current_file = normalize_rel_str(file_match.group("path"))
            if not current_file:
                raise ValueError(f"Empty normalized path in diff file header: {raw_line}")
            current_file_deleted = False
            changed_lines.setdefault(current_file, set())
            continue

        hunk_match = HUNK_RE.match(raw_line)
        if hunk_match:
            if current_file is None and not current_file_deleted:
                raise ValueError(f"Encountered diff hunk without an active file header: {raw_line}")
            old_count_str = hunk_match.group("old_count")
            pending_old = int(old_count_str) if old_count_str is not None else 1
            start = int(hunk_match.group("start"))
            count_str = hunk_match.group("count")
            pending_new = int(count_str) if count_str is not None else 1
            if current_file is not None and pending_new > 0:
                changed_lines[current_file].update(range(start, start + pending_new))

    if pending_old > 0 or pending_new > 0:
        raise ValueError("Truncated diff hunk in git diff output.")

    return changed_lines


def _run_git_stdout(repo_root: Path, git_args: Sequence[str]) -> Tuple[Optional[str], Optional[str]]:
    cmd = ["git", "-c", "core.quotePath=false", "-C", str(repo_root), "--no-pager", *git_args]
    try:
        proc = subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            check=False,
            encoding="utf-8",
            errors="replace",
        )
    except OSError as exc:
        return None, f"Failed to execute git {' '.join(git_args)}: {exc}"
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout or "").strip()
        return None, f"git {' '.join(git_args)} failed (exit {proc.returncode}): {detail}"
    return proc.stdout, None


_COMMIT_OID_RE = re.compile(r"^[0-9a-fA-F]{40,64}$")


def _resolve_commit_revision(
    repo_root: Path,
    raw_rev: str,
    flag_name: str,
) -> Tuple[Optional[str], Optional[str]]:
    rev = raw_rev.strip()
    if not rev:
        return None, f"Empty revision passed to {flag_name}"
    if rev.startswith("-"):
        return None, f"Invalid option-like revision passed to {flag_name}: {raw_rev}"
    if ".." in rev:
        return None, f"Invalid range revision passed to {flag_name} (expected a single commit-ish): {raw_rev}"
    if re.fullmatch(r"0+", rev):
        return None, f"Invalid all-zero revision passed to {flag_name}: {raw_rev}"

    resolved_out, resolve_err = _run_git_stdout(
        repo_root,
        ["rev-parse", "--verify", "--end-of-options", f"{rev}^{{commit}}"],
    )
    if resolve_err or resolved_out is None:
        return None, f"Unable to resolve {flag_name} '{raw_rev}': {resolve_err}"
    resolved_oid = resolved_out.strip()
    if not _COMMIT_OID_RE.fullmatch(resolved_oid):
        return None, f"Resolved {flag_name} '{raw_rev}' is not a valid commit OID: {resolved_oid}"
    return resolved_oid, None


def _git_is_ancestor(repo_root: Path, ancestor: str, descendant: str) -> Tuple[bool, Optional[str]]:
    if not (_COMMIT_OID_RE.fullmatch(ancestor) and _COMMIT_OID_RE.fullmatch(descendant)):
        return False, "invalid commit OID"
    try:
        proc = subprocess.run(
            ["git", "-C", str(repo_root), "--no-pager", "merge-base", "--is-ancestor", ancestor, descendant],
            capture_output=True,
            text=True,
            check=False,
            encoding="utf-8",
            errors="replace",
        )
    except OSError as exc:
        return False, str(exc)
    if proc.returncode == 0:
        return True, None
    if proc.returncode == 1:
        return False, None
    detail = (proc.stderr or proc.stdout or f"exit code {proc.returncode}").strip()
    return False, detail


def collect_git_diff_lines(
    repo_root: Path,
    diff_base: str,
    diff_head: Optional[str],
    source_head: Optional[str] = None,
) -> Tuple[Optional[Dict[str, Set[int]]], Optional[str]]:
    """Run git diff --unified=0 and return added/modified line sets per repo-relative path.

    When *source_head* is supplied (e.g. CI_MERGE_REQUEST_SOURCE_BRANCH_SHA in a
    merged-result or merge-train pipeline where *diff_head* is the merge commit
    checked out on disk), file ownership is restricted to *diff_base..source_head*
    while post-merge line numbers are mapped onto *diff_head* via its first parent
    so unrelated target-branch changes since *diff_base* are excluded.
    """
    resolved_base, base_err = _resolve_commit_revision(repo_root, diff_base, "--diff-base")
    if base_err or resolved_base is None:
        return None, base_err

    if source_head:
        resolved_source, src_err = _resolve_commit_revision(repo_root, source_head, "--source-head")
        if src_err or resolved_source is None:
            return None, src_err

        tested_ref = diff_head if diff_head is not None else "HEAD"
        resolved_tested, tst_err = _resolve_commit_revision(repo_root, tested_ref, "--diff-head")
        if tst_err or resolved_tested is None:
            return None, tst_err

        if resolved_source == resolved_tested:
            diff_out, diff_err = _run_git_stdout(
                repo_root,
                [
                    "diff",
                    "--diff-algorithm=histogram",
                    "--unified=0",
                    "--no-color",
                    "--no-ext-diff",
                    "--src-prefix=a/",
                    "--dst-prefix=b/",
                    "--diff-filter=ACMR",
                    resolved_base,
                    resolved_source,
                    "--",
                ],
            )
            if diff_err or diff_out is None:
                return None, f"git diff failed for base '{diff_base}': {diff_err}"
            try:
                return parse_unified_diff_added_lines(diff_out), None
            except ValueError as exc:
                return None, f"Failed to parse git diff output for base '{diff_base}': {exc}"

        is_ancestor, ancestor_err = _git_is_ancestor(repo_root, resolved_source, resolved_tested)
        if ancestor_err:
            return None, f"git merge-base --is-ancestor failed for '{source_head}': {ancestor_err}"
        if not is_ancestor:
            return (
                None,
                f"--source-head '{source_head}' ({resolved_source}) is not contained in tested commit '{resolved_tested}'",
            )

        names_out, names_err = _run_git_stdout(
            repo_root,
            ["diff", "--name-only", "--no-color", "--no-ext-diff", "--diff-filter=ACMR", resolved_base, resolved_source, "--"],
        )
        if names_err or names_out is None:
            return None, f"git diff --name-only failed for base '{diff_base}': {names_err}"
        mr_paths = {
            normalize_rel_str(line.strip())
            for line in names_out.splitlines()
            if line.strip()
        }
        if not mr_paths:
            return {}, None

        parents_out, par_err = _run_git_stdout(repo_root, ["rev-list", "--parents", "-n", "1", "--end-of-options", resolved_tested])
        if par_err or parents_out is None:
            return None, f"Unable to inspect parents of '{resolved_tested}': {par_err}"
        rev_tokens = parents_out.strip().split()
        parents = rev_tokens[1:]
        if (
            len(parents) < 2
            or not _COMMIT_OID_RE.fullmatch(parents[0])
            or not _COMMIT_OID_RE.fullmatch(parents[1])
        ):
            return (
                None,
                f"Tested commit '{resolved_tested}' is not a merge commit whose second parent contains '{resolved_source}'",
            )
        second_parent_is_ancestor, second_parent_err = _git_is_ancestor(repo_root, resolved_source, parents[1])
        if second_parent_err:
            return (
                None,
                f"git merge-base --is-ancestor failed checking second parent '{parents[1]}' for '{source_head}': {second_parent_err}",
            )
        if not second_parent_is_ancestor:
            return (
                None,
                f"Tested commit '{resolved_tested}' is not a merge commit whose second parent contains '{resolved_source}'",
            )

        target_parent = parents[0]
        merged_out, merged_err = _run_git_stdout(
            repo_root,
            [
                "diff",
                "--diff-algorithm=histogram",
                "--unified=0",
                "--no-color",
                "--no-ext-diff",
                "--src-prefix=a/",
                "--dst-prefix=b/",
                "--diff-filter=ACMR",
                target_parent,
                resolved_tested,
                "--",
            ],
        )
        if merged_err or merged_out is None:
            return None, f"git diff failed between merge target parent '{target_parent}' and '{resolved_tested}': {merged_err}"
        try:
            merged_map = parse_unified_diff_added_lines(merged_out)
        except ValueError as exc:
            return None, f"Failed to parse merged git diff output: {exc}"
        return {rel: lines for rel, lines in merged_map.items() if rel in mr_paths}, None

    diff_args = [
        "diff",
        "--diff-algorithm=histogram",
        "--unified=0",
        "--no-color",
        "--no-ext-diff",
        "--src-prefix=a/",
        "--dst-prefix=b/",
        "--diff-filter=ACMR",
        resolved_base,
    ]
    if diff_head is not None:
        resolved_head, head_err = _resolve_commit_revision(repo_root, diff_head, "--diff-head")
        if head_err or resolved_head is None:
            return None, head_err
        diff_args.append(resolved_head)
    diff_args.append("--")

    diff_out, diff_err = _run_git_stdout(repo_root, diff_args)
    if diff_err or diff_out is None:
        return None, f"git diff failed for base '{diff_base}': {diff_err}"

    try:
        return parse_unified_diff_added_lines(diff_out), None
    except ValueError as exc:
        return None, f"Failed to parse git diff output for base '{diff_base}': {exc}"


def _unquote_cmd_token(token: str) -> str:
    text = token.strip()
    if len(text) >= 2 and text[0] == text[-1] and text[0] in {'"', "'"}:
        quote = text[0]
        inner = text[1:-1]
        if quote == '"':
            inner = inner.replace('\\"', '"')
        return inner
    return text


def _extract_compile_include_dirs(entry: Dict[str, object], default_dir: Path) -> Tuple[Path, ...]:
    """Extract ordered include search paths from one compile_commands.json entry."""
    raw_dir = entry.get("directory")
    base_dir = (
        Path(raw_dir)
        if isinstance(raw_dir, str) and raw_dir.strip() and "\x00" not in raw_dir
        else default_dir
    )

    raw_args = entry.get("arguments")
    if isinstance(raw_args, list) and all(isinstance(item, str) for item in raw_args):
        raw_tokens = list(raw_args)
    else:
        raw_cmd = entry.get("command")
        raw_tokens = (
            [m.group(0) for m in COMMAND_TOKEN_RE.finditer(raw_cmd)]
            if isinstance(raw_cmd, str)
            else []
        )

    if not raw_tokens:
        return ()

    tokens: List[str] = []
    for tok in raw_tokens:
        if tok.startswith("@") and len(tok) > 1:
            rsp_raw = _unquote_cmd_token(tok[1:])
            if rsp_raw and "\x00" not in rsp_raw:
                try:
                    rsp_path = Path(rsp_raw)
                    if not rsp_path.is_absolute():
                        rsp_path = base_dir / rsp_path
                    if rsp_path.is_file():
                        rsp_text = rsp_path.read_text(encoding="utf-8", errors="replace")
                        tokens.extend(m.group(0) for m in COMMAND_TOKEN_RE.finditer(rsp_text))
                        continue
                except (OSError, ValueError):
                    pass
        tokens.append(tok)

    driver_stem = Path(_unquote_cmd_token(tokens[0]).replace("\\", "/")).stem.lower()
    is_cl_driver = driver_stem in {"cl", "clang-cl"}

    separate_flags = {"-I", "/I", "-isystem", "-iquote", "-imsvc", "/imsvc", "-external:I", "/external:I"}
    attached_prefixes = ["-external:I", "-isystem", "-iquote", "-imsvc", "-I"]
    if is_cl_driver:
        attached_prefixes = ["/external:I", "/imsvc", *attached_prefixes, "/I"]

    result: List[Path] = []
    seen: Set[Path] = set()
    idx = 1
    while idx < len(tokens):
        tok = tokens[idx]
        inc_raw: Optional[str] = None
        if tok in separate_flags and idx + 1 < len(tokens):
            inc_raw = _unquote_cmd_token(tokens[idx + 1])
            idx += 2
        else:
            for prefix in attached_prefixes:
                if tok.startswith(prefix) and len(tok) > len(prefix):
                    inc_raw = _unquote_cmd_token(tok[len(prefix) :])
                    break
            idx += 1

        if not inc_raw or "\x00" in inc_raw:
            continue
        try:
            inc_path = Path(inc_raw)
            if not inc_path.is_absolute():
                inc_path = base_dir / inc_path
            resolved_inc = inc_path.resolve()
        except (OSError, ValueError):
            continue
        if resolved_inc not in seen:
            seen.add(resolved_inc)
            result.append(resolved_inc)

    return tuple(result)


def load_compile_include_contexts(
    repo_root: Path,
    build_dirs: Sequence[Path],
) -> Dict[str, List[Tuple[Path, ...]]]:
    """Load distinct include-path search contexts per first-party TU from compile_commands.json."""
    contexts: Dict[str, List[Tuple[Path, ...]]] = {}
    for build_dir in build_dirs:
        db_file = build_dir / "compile_commands.json"
        if not db_file.is_file():
            continue
        try:
            entries = json.loads(db_file.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            continue
        if not isinstance(entries, list):
            continue

        for entry in entries:
            if not isinstance(entry, dict):
                continue
            raw_file_val = entry.get("file")
            if not isinstance(raw_file_val, str) or not raw_file_val.strip() or "\x00" in raw_file_val:
                continue
            entry_dir = entry.get("directory")
            if entry_dir is not None and (
                not isinstance(entry_dir, str) or not entry_dir.strip() or "\x00" in entry_dir
            ):
                continue
            try:
                raw_file = Path(raw_file_val)
                if not raw_file.is_absolute():
                    base_dir = Path(entry_dir) if isinstance(entry_dir, str) else build_dir
                    raw_file = base_dir / raw_file
            except (OSError, ValueError):
                continue
            rel = normalize_rel_path(raw_file, repo_root)
            if not rel or not is_first_party_path(rel, allow_headers=False):
                continue
            inc_dirs = _extract_compile_include_dirs(entry, build_dir)
            tu_ctx_list = contexts.setdefault(rel, [])
            if inc_dirs not in tu_ctx_list:
                tu_ctx_list.append(inc_dirs)
    return contexts


def _resolve_single_include(
    repo_root: Path,
    includer_rel: str,
    inc_str: str,
    is_quoted: bool,
    inc_dirs: Sequence[Tuple[Path, Optional[str]]],
    first_party_headers: Set[str],
    first_party_basenames: Set[str],
    is_file_cache: Dict[Path, bool],
) -> Optional[str]:
    """Resolve one #include directive using the including file's directory and TU include paths."""
    cleaned = inc_str.strip().replace("\\", "/")
    if not cleaned:
        return None
    inc_norm = posixpath.normpath(cleaned)
    if not inc_norm or inc_norm == ".":
        return None
    if posixpath.basename(inc_norm) not in first_party_basenames:
        return None

    def cached_is_file(candidate: Path) -> bool:
        hit = is_file_cache.get(candidate)
        if hit is None:
            hit = candidate.is_file()
            is_file_cache[candidate] = hit
        return hit

    includer_dir = posixpath.dirname(includer_rel)
    local_rel = posixpath.normpath(f"{includer_dir}/{inc_norm}" if includer_dir else inc_norm)

    if is_quoted:
        if not local_rel.startswith(".."):
            if local_rel in first_party_headers:
                return local_rel
            if cached_is_file(repo_root / local_rel):
                return None
        else:
            local_abs = (repo_root / includer_rel).parent / inc_norm
            if cached_is_file(local_abs):
                resolved_rel = normalize_rel_path(local_abs, repo_root)
                return resolved_rel if resolved_rel in first_party_headers else None

    if inc_dirs:
        for inc_abs, inc_repo_rel in inc_dirs:
            if inc_repo_rel is not None:
                cand_rel = posixpath.normpath(f"{inc_repo_rel}/{inc_norm}" if inc_repo_rel else inc_norm)
                if not cand_rel.startswith(".."):
                    if cand_rel in first_party_headers:
                        return cand_rel
                    if cached_is_file(repo_root / cand_rel):
                        return None
                    continue
            cand_abs = inc_abs / inc_norm
            if cached_is_file(cand_abs):
                resolved_rel = normalize_rel_path(cand_abs, repo_root)
                return resolved_rel if resolved_rel in first_party_headers else None
        return None

    # Fallback only when compile_commands.json supplied no -I flags at all (e.g. minimal synthetic unit tests).
    if not is_quoted and not local_rel.startswith("..") and local_rel in first_party_headers:
        return local_rel
    suffix_matches = [h for h in first_party_headers if h == inc_norm or h.endswith(f"/{inc_norm}")]
    if len(suffix_matches) == 1:
        return suffix_matches[0]
    return None


def _build_reverse_include_index(
    repo_root: Path,
    tu_include_contexts: Optional[Dict[str, List[Tuple[Path, ...]]]] = None,
) -> Dict[str, Set[str]]:
    """Build header -> consumer map using exact includer-directory and per-TU -I path resolution."""
    all_first_party: Set[str] = set()
    first_party_headers: Set[str] = set()

    for prefix in FIRST_PARTY_PREFIXES:
        root_dir = repo_root / prefix
        if not root_dir.is_dir():
            continue
        for file_path in root_dir.rglob("*"):
            if not file_path.is_file():
                continue
            rel = normalize_rel_path(file_path, repo_root)
            if rel and is_first_party_path(rel, allow_headers=True):
                all_first_party.add(rel)
                if is_header_path(rel):
                    first_party_headers.add(rel)

    if not first_party_headers:
        return {}

    first_party_basenames = {posixpath.basename(hdr) for hdr in first_party_headers}
    file_includes: Dict[str, List[Tuple[str, bool]]] = {}

    for rel in sorted(all_first_party):
        abs_path = repo_root / rel
        try:
            content = abs_path.read_text(encoding="utf-8", errors="ignore")
        except OSError:
            continue
        directives: List[Tuple[str, bool]] = []
        for line in content.splitlines():
            match = INCLUDE_RE.match(line)
            if not match:
                continue
            directives.append((match.group("inc"), match.group("delim") == '"'))
        if directives:
            file_includes[rel] = directives

    is_file_cache: Dict[Path, bool] = {}
    inc_dir_rel_cache: Dict[Path, Optional[str]] = {}

    def prepare_inc_dirs(raw_dirs: Sequence[Path]) -> Tuple[Tuple[Path, Optional[str]], ...]:
        prepared: List[Tuple[Path, Optional[str]]] = []
        for inc_path in raw_dirs:
            if inc_path not in inc_dir_rel_cache:
                inc_dir_rel_cache[inc_path] = normalize_rel_path(inc_path, repo_root)
            prepared.append((inc_path, inc_dir_rel_cache[inc_path]))
        return tuple(prepared)

    reverse_map: Dict[str, Set[str]] = {}

    if tu_include_contexts:
        for tu_rel, ctx_list in sorted(tu_include_contexts.items()):
            effective_contexts = ctx_list if ctx_list else [()]
            for raw_dirs in effective_contexts:
                prepared_dirs = prepare_inc_dirs(raw_dirs)
                visited_files: Set[str] = {tu_rel}
                stack: List[str] = [tu_rel]
                while stack:
                    cur_rel = stack.pop()
                    for inc_str, is_quoted in file_includes.get(cur_rel, ()):
                        resolved_hdr = _resolve_single_include(
                            repo_root,
                            cur_rel,
                            inc_str,
                            is_quoted,
                            prepared_dirs,
                            first_party_headers,
                            first_party_basenames,
                            is_file_cache,
                        )
                        if not resolved_hdr:
                            continue
                        reverse_map.setdefault(resolved_hdr, set()).add(tu_rel)
                        if resolved_hdr not in visited_files:
                            visited_files.add(resolved_hdr)
                            stack.append(resolved_hdr)
        return reverse_map

    # Context-free fallback when called directly without compile_commands contexts.
    for includer_rel, directives in file_includes.items():
        for inc_str, is_quoted in directives:
            resolved_hdr = _resolve_single_include(
                repo_root,
                includer_rel,
                inc_str,
                is_quoted,
                (),
                first_party_headers,
                first_party_basenames,
                is_file_cache,
            )
            if resolved_hdr:
                reverse_map.setdefault(resolved_hdr, set()).add(includer_rel)

    return reverse_map


def resolve_header_to_tus(
    header_rel: str,
    tu_map: Dict[str, Tuple[Path, Path]],
    reverse_includes: Dict[str, Set[str]],
    max_tus: Optional[int] = None,
) -> List[str]:
    """Resolve a first-party header to all deterministic translation units that include it."""
    selected: Set[str] = set()
    visited: Set[str] = {header_rel}
    frontier: List[str] = [header_rel]

    while frontier:
        next_frontier: List[str] = []
        for current in frontier:
            for includer in sorted(reverse_includes.get(current, ())):
                if includer in visited:
                    continue
                visited.add(includer)
                if includer in tu_map:
                    selected.add(includer)
                elif is_header_path(includer):
                    next_frontier.append(includer)
        frontier = next_frontier

    if not selected:
        header_path = Path(header_rel)
        stem = header_path.stem
        parent_posix = header_path.parent.as_posix()
        for ext in SOURCE_EXTENSIONS:
            same_dir_tu = f"{parent_posix}/{stem}{ext}" if parent_posix != "." else f"{stem}{ext}"
            if same_dir_tu in tu_map:
                selected.add(same_dir_tu)

    ordered = sorted(selected)
    return ordered[:max_tus] if max_tus is not None else ordered


def parse_clang_tidy_output(output: str, repo_root: Path) -> Tuple[List[Diagnostic], List[str]]:
    """Parse clang-tidy stdout/stderr into structured diagnostics and non-file driver errors."""
    diagnostics: List[Diagnostic] = []
    driver_errors: List[str] = []
    lines = output.splitlines()
    idx = 0

    while idx < len(lines):
        line = lines[idx]
        match = DIAG_HEADER_RE.match(line)
        if match:
            severity_raw = match.group("severity")
            raw_file = Path(match.group("file"))
            rel_file = normalize_rel_path(raw_file, repo_root)
            file_display = rel_file if rel_file is not None else match.group("file").replace("\\", "/")
            line_num = int(match.group("line"))
            col_num = int(match.group("col"))
            message = match.group("message").strip()
            check = (match.group("check") or "").strip()

            context: List[str] = []
            idx += 1
            while idx < len(lines):
                peek = lines[idx]
                peek_match = DIAG_HEADER_RE.match(peek)
                if peek_match and peek_match.group("severity") != "note":
                    break
                if DRIVER_ERROR_RE.match(peek):
                    break
                if re.match(r"^\d+\s+warnings?(?:\s+and\s+\d+\s+errors?)?\s+generated\.", peek):
                    idx += 1
                    continue
                if peek.startswith("Suppressed ") or peek.startswith("Use -header-filter="):
                    idx += 1
                    continue
                context.append(peek)
                idx += 1

            if severity_raw == "note":
                continue

            norm_sev = "error" if "error" in severity_raw else "warning"
            if norm_sev == "error" and not check:
                check = "clang-diagnostic-error"
            diagnostics.append(
                Diagnostic(
                    file=file_display,
                    line=line_num,
                    column=col_num,
                    severity=norm_sev,
                    check=check,
                    message=message,
                    context_lines=tuple(context[:12]),
                )
            )
            continue

        drv_match = DRIVER_ERROR_RE.match(line.strip())
        if drv_match:
            driver_errors.append(line.strip())
        elif line.strip().startswith("Error while processing "):
            driver_errors.append(line.strip())
        idx += 1

    return diagnostics, driver_errors


def run_clang_tidy_on_tu(
    clang_tidy_bin: str,
    config_file: Path,
    repo_root: Path,
    tu_rel_path: str,
    tu_abs_path: Path,
    build_dir: Path,
) -> TuRunResult:
    """Invoke clang-tidy on a single translation unit."""
    start = time.monotonic()
    cmd = [
        clang_tidy_bin,
        f"--config-file={config_file}",
        "-p",
        str(build_dir),
        "--quiet",
        str(tu_abs_path),
    ]
    try:
        proc = subprocess.run(
            cmd,
            cwd=repo_root,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=False,
            timeout=300,
        )
    except subprocess.TimeoutExpired:
        return TuRunResult(
            tu_rel_path=tu_rel_path,
            build_dir=str(build_dir),
            returncode=EXIT_ERROR,
            driver_errors=[f"clang-tidy timed out after 300s on {tu_rel_path}"],
            elapsed_sec=time.monotonic() - start,
        )
    except OSError as exc:
        return TuRunResult(
            tu_rel_path=tu_rel_path,
            build_dir=str(build_dir),
            returncode=EXIT_ERROR,
            driver_errors=[f"Failed to run clang-tidy on {tu_rel_path}: {exc}"],
            elapsed_sec=time.monotonic() - start,
        )

    combined = "\n".join(part for part in (proc.stdout, proc.stderr) if part)
    diagnostics, driver_errors = parse_clang_tidy_output(combined, repo_root)
    has_error_diag = any(diag.severity == "error" for diag in diagnostics)
    if proc.returncode != 0 and not has_error_diag and not driver_errors:
        driver_errors.append(
            f"clang-tidy exited with code {proc.returncode} on {tu_rel_path} without structured error diagnostics."
        )

    return TuRunResult(
        tu_rel_path=tu_rel_path,
        build_dir=str(build_dir),
        returncode=proc.returncode,
        diagnostics=diagnostics,
        driver_errors=driver_errors,
        elapsed_sec=time.monotonic() - start,
    )


def select_smoke_tu(tu_map: Dict[str, Tuple[Path, Path]]) -> str:
    """Pick a fast, deterministic first-party translation unit for empty-diff config/DB verification."""
    non_tools = [k for k in tu_map.keys() if not is_tools_path(k)]
    preferred = (
        "ffx-api/src/ffx_provider.cpp",
        "sdk/src/shared/ffx_assert.cpp",
        "sdk/src/components/nss/ffx_nss.cpp",
    )
    for candidate in preferred:
        if candidate in tu_map:
            return candidate
    if non_tools:
        return sorted(non_tools)[0]
    return sorted(tu_map.keys())[0]


SDK_TOOLS_PARENT_CMAKE_REL_PATH = "sdk/CMakeLists.txt"


def _tools_smoke_subtree_prefixes(
    diff_rel_files: Sequence[str],
    repo_root: Optional[Path] = None,
    *,
    include_capture_for_sdk_cmake: bool = False,
) -> List[str]:
    """Return sdk/tools subtree prefixes whose CMake/config changed in diff_rel_files."""
    prefixes: Set[str] = set()
    known_subtrees = (
        "sdk/tools/ffx_model_parser/",
        "sdk/tools/ffx_shader_compiler/",
        "sdk/tools/capture/",
    )
    for raw_rel in diff_rel_files:
        rel = normalize_rel_str(raw_rel)
        if rel == SDK_TOOLS_PARENT_CMAKE_REL_PATH:
            sdk_cmake_subtrees = [
                "sdk/tools/ffx_model_parser/",
                "sdk/tools/ffx_shader_compiler/",
            ]
            if include_capture_for_sdk_cmake:
                sdk_cmake_subtrees.append("sdk/tools/capture/")
            for sub in sdk_cmake_subtrees:
                if repo_root is None or (repo_root / sub / "CMakeLists.txt").is_file():
                    prefixes.add(sub)
            continue
        if not (is_tools_path(rel) and is_clang_tidy_smoke_trigger_path(rel)):
            continue
        matched_sub = False
        for sub in known_subtrees:
            if rel.startswith(sub):
                prefixes.add(sub)
                matched_sub = True
                break
        if not matched_sub:
            prefixes.add("sdk/tools/")
    return sorted(prefixes)


def _has_samples_smoke_trigger(diff_rel_files: Sequence[str]) -> bool:
    """Return True when diff_rel_files modifies samples/ CMake or sample dependency scripts."""
    return any(
        normalize_rel_str(rel).startswith("samples/") and is_clang_tidy_smoke_trigger_path(rel)
        for rel in diff_rel_files
    )


def _synthetic_preconfigure_include_contexts(repo_root: Path) -> Dict[str, List[Tuple[Path, ...]]]:
    """Build lightweight include contexts for samples/ and sdk/tools/ TUs before CMake configure."""
    contexts: Dict[str, List[Tuple[Path, ...]]] = {}
    samples_common_dirs = (
        repo_root / "samples" / "src",
        repo_root / "samples" / "framework",
        repo_root / "samples" / "app",
        repo_root / "samples" / "app" / "apps",
        repo_root / "samples" / "app" / "plugins",
        repo_root / "ffx-api" / "include" / "ffx_api",
        repo_root / "ffx-api" / "include",
        repo_root / "sdk" / "include",
    )
    for rel in sorted(_discover_first_party_sources(repo_root, include_tools=True)):
        tu_parent = (repo_root / rel).parent
        if rel.startswith("samples/"):
            contexts[rel] = [(tu_parent, *samples_common_dirs)]
        elif rel.startswith("sdk/tools/capture/"):
            contexts[rel] = [
                (
                    tu_parent,
                    repo_root / "sdk" / "src" / "capture" / "include",
                    repo_root / "sdk" / "include",
                    repo_root / "sdk" / "src",
                )
            ]
        elif rel.startswith("sdk/tools/ffx_model_parser/"):
            contexts[rel] = [
                (
                    tu_parent,
                    repo_root / "sdk" / "tools" / "ffx_model_parser" / "src",
                    repo_root / "sdk" / "include",
                )
            ]
        elif rel.startswith("sdk/tools/ffx_shader_compiler/"):
            contexts[rel] = [
                (
                    tu_parent,
                    repo_root / "sdk" / "tools" / "ffx_shader_compiler" / "src",
                    repo_root / "sdk" / "include",
                )
            ]
    return contexts


def resolve_scope_target_requirements(
    repo_root: Path,
    *,
    all_mode: bool,
    requested_rel_files: Sequence[str],
    diff_rel_files: Sequence[str],
    include_capture_for_sdk_cmake: bool = False,
) -> Tuple[bool, bool, bool]:
    """Return (needs_samples_targets, needs_tools_targets, needs_capture_tool_targets) for the requested scope."""
    has_samples_tree = (repo_root / "samples" / "CMakeLists.txt").is_file()
    has_tools_tree = (repo_root / "sdk" / "tools" / "ffx_shader_compiler" / "CMakeLists.txt").is_file()
    has_capture_tool_tree = (repo_root / "sdk" / "tools" / "capture" / "CMakeLists.txt").is_file()

    if all_mode:
        return has_samples_tree, has_tools_tree, (has_tools_tree and has_capture_tool_tree)

    norm_requested = [normalize_rel_str(f) for f in requested_rel_files]
    tools_smoke_prefixes = (
        _tools_smoke_subtree_prefixes(
            diff_rel_files,
            repo_root=repo_root,
            include_capture_for_sdk_cmake=include_capture_for_sdk_cmake,
        )
        if has_tools_tree
        else []
    )

    needs_samples = has_samples_tree and (
        any(f.startswith("samples/") for f in norm_requested)
        or _has_samples_smoke_trigger(diff_rel_files)
    )
    needs_capture_tool = has_capture_tool_tree and (
        any(f.startswith("sdk/tools/capture/") for f in norm_requested)
        or any(prefix in {"sdk/tools/capture/", "sdk/tools/"} for prefix in tools_smoke_prefixes)
    )
    needs_tools = (
        any(is_tools_path(f) for f in norm_requested)
        or bool(tools_smoke_prefixes)
        or needs_capture_tool
    )

    header_inputs = [f for f in norm_requested if is_header_path(f)]
    if header_inputs and (not needs_samples or not needs_capture_tool or not needs_tools):
        synth_contexts = _synthetic_preconfigure_include_contexts(repo_root)
        if synth_contexts:
            pseudo_tu_map: Dict[str, Tuple[Path, Path]] = {
                tu: (repo_root / tu, repo_root) for tu in synth_contexts.keys()
            }
            reverse_includes = _build_reverse_include_index(repo_root, synth_contexts)
            for hdr in header_inputs:
                for consumer_tu in resolve_header_to_tus(hdr, pseudo_tu_map, reverse_includes):
                    if has_samples_tree and consumer_tu.startswith("samples/"):
                        needs_samples = True
                    if is_tools_path(consumer_tu):
                        needs_tools = True
                    if has_capture_tool_tree and consumer_tu.startswith("sdk/tools/capture/"):
                        needs_capture_tool = True

    return needs_samples, needs_tools, needs_capture_tool


def _select_diff_smoke_tus(
    tu_map: Dict[str, Tuple[Path, Path]],
    diff_rel_files: Sequence[str],
    already_selected_tus: Sequence[str],
    tools_smoke_prefixes: Optional[Sequence[str]] = None,
) -> Tuple[List[str], Optional[str]]:
    """Select smoke TUs covering changed build/config subtrees not already covered by C/C++ changes."""
    selected = set(already_selected_tus)
    smoke_tus: List[str] = []

    effective_tools_prefixes = (
        list(tools_smoke_prefixes)
        if tools_smoke_prefixes is not None
        else _tools_smoke_subtree_prefixes(diff_rel_files)
    )
    for prefix in effective_tools_prefixes:
        if any(tu.startswith(prefix) for tu in selected):
            continue
        candidates = sorted(tu for tu in tu_map.keys() if tu.startswith(prefix))
        if not candidates:
            return (
                [],
                f"Changed sdk/tools build/config file(s) under '{prefix}' produced no translation units "
                "in compile_commands.json.",
            )
        chosen = candidates[0]
        selected.add(chosen)
        smoke_tus.append(chosen)

    if _has_samples_smoke_trigger(diff_rel_files) and not any(tu.startswith("samples/") for tu in selected):
        sample_candidates = sorted(tu for tu in tu_map.keys() if tu.startswith("samples/"))
        if not sample_candidates:
            return (
                [],
                "Changed samples/ build/config file(s) produced no translation units in compile_commands.json.",
            )
        chosen_sample = sample_candidates[0]
        selected.add(chosen_sample)
        smoke_tus.append(chosen_sample)

    for rel in diff_rel_files:
        for candidate_tu in SHADER_RECIPE_SMOKE_TUS.get(normalize_rel_str(rel), ()):
            if candidate_tu in tu_map and candidate_tu not in selected:
                selected.add(candidate_tu)
                smoke_tus.append(candidate_tu)

    has_non_tools_trigger = any(
        not is_tools_path(rel)
        and not normalize_rel_str(rel).startswith("samples/")
        and is_clang_tidy_smoke_trigger_path(rel)
        for rel in diff_rel_files
    )
    has_non_tools_selected = any(
        not is_tools_path(tu) and not tu.startswith("samples/") for tu in selected
    )
    if (not selected) or (has_non_tools_trigger and not has_non_tools_selected and not already_selected_tus):
        core_smoke = select_smoke_tu(tu_map)
        if core_smoke not in selected:
            selected.add(core_smoke)
            smoke_tus.append(core_smoke)

    return sorted(smoke_tus), None


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Run clang-tidy static analysis on changed files, explicit files, or all first-party code."
    )
    parser.add_argument(
        "-p",
        "--build-dir",
        default="build_clang_tidy",
        help="Path to CMake build directory containing compile_commands.json (default: build_clang_tidy).",
    )
    parser.add_argument(
        "--extra-build-dir",
        action="append",
        default=[],
        help="Additional CMake build directory containing compile_commands.json (repeatable).",
    )
    parser.add_argument(
        "--configure",
        action="store_true",
        help="Automatically configure Ninja compile_commands.json and generated shader headers if needed.",
    )
    parser.add_argument(
        "--fetch-sample-deps",
        action="store_true",
        help="Fetch third-party sample dependencies on demand only when the resolved scope requires samples/ or sdk/tools/capture/.",
    )
    parser.add_argument(
        "--clang-tidy-binary",
        default=None,
        help="Explicit clang-tidy binary name or path (defaults to CLANG_TIDY_BINARY, clang-tidy-18, clang-tidy).",
    )
    parser.add_argument(
        "--config-file",
        default=None,
        help=f"Path to .clang-tidy config file (defaults to <repo-root>/{DEFAULT_CONFIG_REL_PATH}).",
    )
    parser.add_argument(
        "--diff-base",
        default=None,
        help="Git base revision for diff-scoped enforcement (enforces findings on added/modified lines).",
    )
    parser.add_argument(
        "--diff-head",
        default=None,
        help="Optional Git head revision for diff-scoped enforcement (defaults to working tree / HEAD).",
    )
    parser.add_argument(
        "--source-head",
        default=None,
        help="Optional MR source-branch commit SHA when --diff-head is a merged-result or merge-train commit.",
    )
    parser.add_argument(
        "--files",
        nargs="+",
        default=None,
        help="Explicit list of source or header files to analyze.",
    )
    parser.add_argument(
        "--all",
        action="store_true",
        help="Analyze all first-party translation units in compile_commands.json.",
    )
    parser.add_argument(
        "--audit",
        action="store_true",
        help="Report all findings without failing on warnings (still fails with exit 2 on tool/AST errors).",
    )
    parser.add_argument(
        "-j",
        "--jobs",
        type=int,
        default=None,
        help="Number of parallel clang-tidy worker threads (defaults to CLANG_TIDY_JOBS or up to 8).",
    )
    parser.add_argument(
        "--log-file",
        default=None,
        help="Optional path to write full human-readable clang-tidy output.",
    )
    parser.add_argument(
        "--report-file",
        default=None,
        help="Optional path to write structured JSON analysis summary.",
    )
    return parser


MAX_CLANG_TIDY_JOBS = 256


def _resolve_jobs(cli_jobs: Optional[int]) -> int:
    if cli_jobs is not None:
        if cli_jobs < 1 or cli_jobs > MAX_CLANG_TIDY_JOBS:
            raise ValueError(
                f"--jobs must be between 1 and {MAX_CLANG_TIDY_JOBS}; got {cli_jobs}."
            )
        return cli_jobs
    env_val = os.environ.get("CLANG_TIDY_JOBS")
    if env_val is not None and env_val != "":
        stripped = env_val.strip()
        if not stripped:
            raise ValueError(
                f"CLANG_TIDY_JOBS must be an integer between 1 and {MAX_CLANG_TIDY_JOBS}; got {env_val!r}."
            )
        try:
            parsed = int(stripped, 10)
        except ValueError as exc:
            raise ValueError(
                f"CLANG_TIDY_JOBS must be an integer between 1 and {MAX_CLANG_TIDY_JOBS}; got {env_val!r}."
            ) from exc
        if parsed < 1 or parsed > MAX_CLANG_TIDY_JOBS:
            raise ValueError(
                f"CLANG_TIDY_JOBS must be between 1 and {MAX_CLANG_TIDY_JOBS}; got {parsed}."
            )
        return parsed
    return max(1, min(os.cpu_count() or 4, 8))


def _write_outputs(
    log_lines: Sequence[str],
    log_file: Optional[str],
    report_payload: Dict[str, object],
    report_file: Optional[str],
) -> None:
    text = "\n".join(log_lines) + "\n"
    if log_file:
        log_path = Path(log_file)
        log_path.parent.mkdir(parents=True, exist_ok=True)
        log_path.write_text(text, encoding="utf-8")
    if report_file:
        rep_path = Path(report_file)
        rep_path.parent.mkdir(parents=True, exist_ok=True)
        rep_path.write_text(json.dumps(report_payload, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def main(argv: Optional[Sequence[str]] = None) -> int:
    start_time = time.monotonic()
    args = build_arg_parser().parse_args(argv)

    if args.all and (args.diff_base or args.files):
        print(
            "error: --all cannot be combined with --diff-base or --files.",
            file=sys.stderr,
        )
        return EXIT_ERROR
    if args.diff_head and not args.diff_base:
        print(
            "error: --diff-head requires --diff-base.",
            file=sys.stderr,
        )
        return EXIT_ERROR
    if args.diff_head and args.files:
        print(
            "error: --files cannot be combined with --diff-head; --diff-head analyzes committed Git revisions only.",
            file=sys.stderr,
        )
        return EXIT_ERROR
    if not (args.diff_base or args.files or args.all):
        print(
            "error: specify a scope mode: --diff-base <rev> (optionally with --files <path...>), --files <path...>, or --all.",
            file=sys.stderr,
        )
        return EXIT_ERROR

    repo_root = Path(__file__).resolve().parent.parent
    config_file = Path(args.config_file).resolve() if args.config_file else (repo_root / DEFAULT_CONFIG_REL_PATH)
    mode_name = "diff" if args.diff_base else ("files" if args.files else "all")
    log_lines: List[str] = []

    def emit(line: str, *, err: bool = False) -> None:
        log_lines.append(line)
        print(line, file=sys.stderr if err else sys.stdout)

    try:
        jobs = _resolve_jobs(args.jobs)
    except ValueError as exc:
        msg = f"error: {exc}"
        emit(msg, err=True)
        _write_outputs(
            log_lines,
            args.log_file,
            {"status": "error", "exit_code": EXIT_ERROR, "mode": mode_name, "error": msg},
            args.report_file,
        )
        return EXIT_ERROR

    clang_tidy_bin = find_clang_tidy_binary(args.clang_tidy_binary)
    if not clang_tidy_bin:
        msg = "error: clang-tidy executable not found. Install clang-tidy or set --clang-tidy-binary."
        emit(msg, err=True)
        _write_outputs(
            log_lines,
            args.log_file,
            {"status": "error", "exit_code": EXIT_ERROR, "mode": mode_name, "error": msg},
            args.report_file,
        )
        return EXIT_ERROR

    ok_cfg, version_text, cfg_err = check_tool_and_config(clang_tidy_bin, config_file)
    if not ok_cfg:
        emit(f"error: {cfg_err}", err=True)
        _write_outputs(
            log_lines,
            args.log_file,
            {
                "status": "error",
                "exit_code": EXIT_ERROR,
                "mode": mode_name,
                "clang_tidy_binary": clang_tidy_bin,
                "clang_tidy_version": version_text,
                "error": cfg_err,
            },
            args.report_file,
        )
        return EXIT_ERROR

    emit(f"[clang-tidy] Using {clang_tidy_bin} ({version_text})")

    # Resolve scope inputs before loading/configuring DB so we know whether sdk/tools DB is needed.
    changed_lines_by_file: Dict[str, Set[int]] = {}
    diff_rel_files: List[str] = []
    requested_rel_files: List[str] = []
    diff_map: Dict[str, Set[int]] = {}

    if args.diff_base:
        collected_diff_map, diff_err = collect_git_diff_lines(
            repo_root,
            args.diff_base,
            args.diff_head,
            source_head=args.source_head,
        )
        if diff_err or collected_diff_map is None:
            emit(f"error: {diff_err}", err=True)
            _write_outputs(
                log_lines,
                args.log_file,
                {
                    "status": "error",
                    "exit_code": EXIT_ERROR,
                    "mode": mode_name,
                    "clang_tidy_version": version_text,
                    "error": diff_err,
                },
                args.report_file,
            )
            return EXIT_ERROR
        diff_map = collected_diff_map
        diff_rel_files = sorted(diff_map.keys())
        changed_lines_by_file = {
            rel: set(lines) for rel, lines in diff_map.items() if is_first_party_path(rel, allow_headers=True)
        }
        requested_rel_files = sorted(changed_lines_by_file.keys())

    if args.files:
        explicit_rel_files: List[str] = []
        for raw_f in args.files:
            candidate = Path(raw_f)
            if not candidate.is_absolute():
                candidate = repo_root / candidate
            if not candidate.is_file():
                msg = f"Specified file does not exist: {raw_f}"
                emit(f"error: {msg}", err=True)
                _write_outputs(
                    log_lines,
                    args.log_file,
                    {"status": "error", "exit_code": EXIT_ERROR, "mode": mode_name, "error": msg},
                    args.report_file,
                )
                return EXIT_ERROR
            rel = normalize_rel_path(candidate, repo_root)
            if not rel or not is_first_party_path(rel, allow_headers=True):
                msg = f"Specified file is outside first-party C/C++ analysis scope: {raw_f}"
                emit(f"error: {msg}", err=True)
                _write_outputs(
                    log_lines,
                    args.log_file,
                    {"status": "error", "exit_code": EXIT_ERROR, "mode": mode_name, "error": msg},
                    args.report_file,
                )
                return EXIT_ERROR
            explicit_rel_files.append(rel)
            if args.diff_base and args.diff_head is None and rel not in diff_map:
                file_text = candidate.read_text(encoding="utf-8", errors="replace")
                line_count = max(1, len(file_text.splitlines()))
                changed_lines_by_file.setdefault(rel, set()).update(range(1, line_count + 1))
        if args.diff_base:
            diff_rel_files = sorted(set(diff_rel_files) | set(explicit_rel_files))
        requested_rel_files = sorted(set(requested_rel_files) | set(explicit_rel_files))

    try:
        primary_build_dir = _resolve_build_dir_arg(
            repo_root, args.build_dir, option_name="--build-dir"
        )
        build_dirs: List[Path] = [primary_build_dir]
        for extra in args.extra_build_dir:
            extra_path = _resolve_build_dir_arg(
                repo_root, extra, option_name="--extra-build-dir"
            )
            build_dirs.append(extra_path)
    except ValueError as exc:
        build_dir_err = str(exc)
        emit(f"error: {build_dir_err}", err=True)
        _write_outputs(
            log_lines,
            args.log_file,
            {"status": "error", "exit_code": EXIT_ERROR, "mode": mode_name, "error": build_dir_err},
            args.report_file,
        )
        return EXIT_ERROR

    has_samples_tree = (repo_root / "samples" / "CMakeLists.txt").is_file()
    has_tools_tree = (repo_root / "sdk" / "tools" / "ffx_shader_compiler" / "CMakeLists.txt").is_file()
    include_capture_for_sdk_cmake = bool(
        args.configure and (args.fetch_sample_deps or _capture_tool_dependencies_ready(repo_root))
    )
    diff_tools_smoke_prefixes = (
        _tools_smoke_subtree_prefixes(
            diff_rel_files,
            repo_root=repo_root,
            include_capture_for_sdk_cmake=include_capture_for_sdk_cmake,
        )
        if (args.diff_base and has_tools_tree)
        else []
    )
    has_samples_smoke_trigger = _has_samples_smoke_trigger(diff_rel_files) if args.diff_base else False
    has_shader_recipe_smoke_trigger = (
        any(normalize_rel_str(rel) in SHADER_RECIPE_SMOKE_TUS for rel in diff_rel_files) if args.diff_base else False
    )
    needs_samples_targets, needs_tools_targets, needs_capture_tool_targets = resolve_scope_target_requirements(
        repo_root,
        all_mode=bool(args.all),
        requested_rel_files=requested_rel_files,
        diff_rel_files=diff_rel_files if args.diff_base else (),
        include_capture_for_sdk_cmake=include_capture_for_sdk_cmake,
    )
    needs_samples_db = bool(
        needs_samples_targets
        or (args.all and has_samples_tree)
    )
    samples_build_dir = primary_build_dir.parent / f"{primary_build_dir.name}_samples"

    needs_tools_db = (
        needs_tools_targets
        or bool(diff_tools_smoke_prefixes)
        or (args.all and has_tools_tree)
    )
    tools_build_dir = primary_build_dir.parent / f"{primary_build_dir.name}_tools"

    if args.fetch_sample_deps and (
        (needs_samples_targets and not _sample_dependencies_ready(repo_root))
        or (needs_capture_tool_targets and not _capture_tool_dependencies_ready(repo_root))
    ):
        emit("[clang-tidy] Fetching required third-party sample dependencies for current analysis scope ...")
        fetch_err = fetch_sample_dependencies(repo_root)
        if fetch_err:
            emit(f"error: {fetch_err}", err=True)
            _write_outputs(
                log_lines,
                args.log_file,
                {"status": "error", "exit_code": EXIT_ERROR, "mode": mode_name, "error": fetch_err},
                args.report_file,
            )
            return EXIT_ERROR

    if args.configure:
        missing_deps_err = (
            _missing_all_mode_dependencies(repo_root)
            if args.all
            else _missing_scoped_sample_dependencies(
                repo_root,
                needs_samples_targets=needs_samples_targets,
                needs_capture_tool_targets=needs_capture_tool_targets,
            )
        )
        if missing_deps_err:
            emit(f"error: {missing_deps_err}", err=True)
            _write_outputs(
                log_lines,
                args.log_file,
                {"status": "error", "exit_code": EXIT_ERROR, "mode": mode_name, "error": missing_deps_err},
                args.report_file,
            )
            return EXIT_ERROR

        emit(f"[clang-tidy] Configuring compilation database in {primary_build_dir} ...")
        cfg_db_err = configure_compile_db(
            repo_root,
            primary_build_dir,
            clang_tidy_bin,
        )
        if cfg_db_err:
            emit(f"error: {cfg_db_err}", err=True)
            _write_outputs(
                log_lines,
                args.log_file,
                {"status": "error", "exit_code": EXIT_ERROR, "mode": mode_name, "error": cfg_db_err},
                args.report_file,
            )
            return EXIT_ERROR
        if needs_samples_db and samples_build_dir not in build_dirs:
            emit(f"[clang-tidy] Configuring samples compilation database in {samples_build_dir} ...")
            samples_err = configure_compile_db(repo_root, samples_build_dir, clang_tidy_bin, samples_only=True)
            if samples_err:
                emit(f"error: {samples_err}", err=True)
                _write_outputs(
                    log_lines,
                    args.log_file,
                    {"status": "error", "exit_code": EXIT_ERROR, "mode": mode_name, "error": samples_err},
                    args.report_file,
                )
                return EXIT_ERROR
            build_dirs.append(samples_build_dir)
        if needs_tools_db and tools_build_dir not in build_dirs:
            emit(f"[clang-tidy] Configuring tools compilation database in {tools_build_dir} ...")
            tools_err = configure_compile_db(repo_root, tools_build_dir, clang_tidy_bin, tools_only=True)
            if tools_err:
                emit(f"error: {tools_err}", err=True)
                _write_outputs(
                    log_lines,
                    args.log_file,
                    {"status": "error", "exit_code": EXIT_ERROR, "mode": mode_name, "error": tools_err},
                    args.report_file,
                )
                return EXIT_ERROR
            build_dirs.append(tools_build_dir)
    else:
        if (
            needs_samples_db
            and samples_build_dir not in build_dirs
            and (samples_build_dir / "compile_commands.json").is_file()
        ):
            build_dirs.append(samples_build_dir)
        if (
            needs_tools_db
            and tools_build_dir not in build_dirs
            and (tools_build_dir / "compile_commands.json").is_file()
        ):
            build_dirs.append(tools_build_dir)

    gen_err = ensure_generated_headers(repo_root, primary_build_dir)
    if gen_err:
        emit(f"error: {gen_err}", err=True)
        _write_outputs(
            log_lines,
            args.log_file,
            {"status": "error", "exit_code": EXIT_ERROR, "mode": mode_name, "error": gen_err},
            args.report_file,
        )
        return EXIT_ERROR

    tu_map, db_err = load_compile_databases(repo_root, build_dirs)
    if db_err or tu_map is None:
        emit(f"error: {db_err}", err=True)
        _write_outputs(
            log_lines,
            args.log_file,
            {"status": "error", "exit_code": EXIT_ERROR, "mode": mode_name, "error": db_err},
            args.report_file,
        )
        return EXIT_ERROR

    # Determine target translation units.
    target_tus: List[str] = []
    smoke_check_only = False

    if args.all:
        coverage_err = _check_all_mode_target_coverage(repo_root, tu_map, include_tools=True)
        if coverage_err:
            emit(f"error: {coverage_err}", err=True)
            _write_outputs(
                log_lines,
                args.log_file,
                {"status": "error", "exit_code": EXIT_ERROR, "mode": mode_name, "error": coverage_err},
                args.report_file,
            )
            return EXIT_ERROR
        target_tus = sorted(tu_map.keys())
    elif not requested_rel_files:
        # Diff had no first-party C/C++ changes; run smoke check(s) to prove config + affected DB integrity.
        smoke_tus, smoke_err = _select_diff_smoke_tus(
            tu_map, diff_rel_files, [], tools_smoke_prefixes=diff_tools_smoke_prefixes
        )
        if smoke_err:
            emit(f"error: {smoke_err}", err=True)
            _write_outputs(
                log_lines,
                args.log_file,
                {"status": "error", "exit_code": EXIT_ERROR, "mode": mode_name, "error": smoke_err},
                args.report_file,
            )
            return EXIT_ERROR
        target_tus = smoke_tus
        smoke_check_only = True
        emit(
            f"[clang-tidy] No first-party C/C++ files changed since {args.diff_base}; "
            f"running smoke verification on {', '.join(target_tus)}."
        )
    else:
        need_headers = any(is_header_path(f) for f in requested_rel_files)
        tu_include_contexts = load_compile_include_contexts(repo_root, build_dirs) if need_headers else None
        reverse_includes = _build_reverse_include_index(repo_root, tu_include_contexts) if need_headers else {}
        selected_set: Set[str] = set()
        unmapped_files: List[str] = []

        for rel in requested_rel_files:
            if is_header_path(rel):
                mapped = resolve_header_to_tus(rel, tu_map, reverse_includes)
                if not mapped:
                    unmapped_files.append(rel)
                else:
                    selected_set.update(mapped)
            else:
                if rel not in tu_map:
                    unmapped_files.append(rel)
                else:
                    selected_set.add(rel)

        if unmapped_files:
            joined = ", ".join(unmapped_files)
            msg = (
                f"Changed/requested first-party C/C++ file(s) could not be mapped to any translation unit "
                f"in compile_commands.json: {joined}"
            )
            emit(f"error: {msg}", err=True)
            _write_outputs(
                log_lines,
                args.log_file,
                {
                    "status": "error",
                    "exit_code": EXIT_ERROR,
                    "mode": mode_name,
                    "unmapped_files": unmapped_files,
                    "error": msg,
                },
                args.report_file,
            )
            return EXIT_ERROR

        if args.diff_base and (
            diff_tools_smoke_prefixes or has_samples_smoke_trigger or has_shader_recipe_smoke_trigger
        ):
            extra_smoke_tus, smoke_err = _select_diff_smoke_tus(
                tu_map,
                diff_rel_files,
                sorted(selected_set),
                tools_smoke_prefixes=diff_tools_smoke_prefixes,
            )
            if smoke_err:
                emit(f"error: {smoke_err}", err=True)
                _write_outputs(
                    log_lines,
                    args.log_file,
                    {"status": "error", "exit_code": EXIT_ERROR, "mode": mode_name, "error": smoke_err},
                    args.report_file,
                )
                return EXIT_ERROR
            if extra_smoke_tus:
                emit(
                    f"[clang-tidy] Adding build-graph smoke verification for: "
                    f"{', '.join(extra_smoke_tus)}."
                )
                selected_set.update(extra_smoke_tus)

        target_tus = sorted(selected_set)

    emit(f"[clang-tidy] Analyzing {len(target_tus)} translation unit(s) with {jobs} worker(s)...")

    tu_results: List[TuRunResult] = []
    with ThreadPoolExecutor(max_workers=min(jobs, max(1, len(target_tus)))) as pool:
        future_map = {
            pool.submit(
                run_clang_tidy_on_tu,
                clang_tidy_bin,
                config_file,
                repo_root,
                tu_rel,
                tu_map[tu_rel][0],
                tu_map[tu_rel][1],
            ): tu_rel
            for tu_rel in target_tus
        }
        for future in as_completed(future_map):
            tu_results.append(future.result())

    tu_results.sort(key=lambda r: r.tu_rel_path)

    seen_keys: Set[Tuple[str, int, int, str, str, str]] = set()
    compile_errors: List[Diagnostic] = []
    driver_errors: List[str] = []
    enforced_warnings: List[Diagnostic] = []
    suppressed_legacy_warnings: List[Diagnostic] = []

    for res in tu_results:
        res_has_error = any(diag.severity == "error" for diag in res.diagnostics)
        if res.returncode != 0 and not res_has_error and not res.driver_errors:
            fallback_drv = (
                f"clang-tidy exited with code {res.returncode} on {res.tu_rel_path} "
                "without structured error diagnostics."
            )
            if fallback_drv not in driver_errors:
                driver_errors.append(fallback_drv)
        for drv in res.driver_errors:
            if drv not in driver_errors:
                driver_errors.append(drv)
        for diag in res.diagnostics:
            key = diag.dedup_key()
            if key in seen_keys:
                continue
            seen_keys.add(key)

            if diag.severity == "error":
                compile_errors.append(diag)
                continue

            if not is_first_party_path(diag.file, allow_headers=True):
                continue

            if smoke_check_only:
                suppressed_legacy_warnings.append(diag)
            elif args.diff_base:
                changed_lines = changed_lines_by_file.get(diag.file)
                if changed_lines and diag.line in changed_lines:
                    enforced_warnings.append(diag)
                else:
                    suppressed_legacy_warnings.append(diag)
            elif args.files:
                if diag.file in requested_rel_files:
                    enforced_warnings.append(diag)
                else:
                    suppressed_legacy_warnings.append(diag)
            else:
                enforced_warnings.append(diag)

    compile_errors.sort(key=lambda d: (d.file, d.line, d.column, d.check))
    enforced_warnings.sort(key=lambda d: (d.file, d.line, d.column, d.check))
    suppressed_legacy_warnings.sort(key=lambda d: (d.file, d.line, d.column, d.check))

    for drv in driver_errors:
        emit(drv, err=True)
    for err_diag in compile_errors:
        emit(err_diag.format_human(), err=True)
    for warn_diag in enforced_warnings:
        emit(warn_diag.format_human())

    elapsed = round(time.monotonic() - start_time, 2)

    if driver_errors or compile_errors:
        exit_code = EXIT_ERROR
        status = "error"
        emit(
            f"[clang-tidy] ERROR: {len(compile_errors)} compiler/AST error(s) and "
            f"{len(driver_errors)} invocation error(s) in {elapsed:.2f}s.",
            err=True,
        )
    elif enforced_warnings and not args.audit:
        exit_code = EXIT_FINDINGS
        status = "findings"
        emit(
            f"[clang-tidy] FAILED: {len(enforced_warnings)} static analysis finding(s) "
            f"(suppressed {len(suppressed_legacy_warnings)} unchanged-line warning(s)) in {elapsed:.2f}s.",
            err=True,
        )
    else:
        exit_code = EXIT_OK
        status = "audit_clean" if (args.audit and enforced_warnings) else "clean"
        emit(
            f"[clang-tidy] PASSED ({status}): {len(enforced_warnings)} finding(s), "
            f"{len(suppressed_legacy_warnings)} unchanged-line warning(s) suppressed across "
            f"{len(target_tus)} TU(s) in {elapsed:.2f}s."
        )

    by_check: Dict[str, int] = {}
    for diag in enforced_warnings:
        by_check[diag.check] = by_check.get(diag.check, 0) + 1

    report_payload: Dict[str, object] = {
        "status": status,
        "exit_code": exit_code,
        "mode": mode_name,
        "audit": bool(args.audit),
        "smoke_check_only": smoke_check_only,
        "clang_tidy_binary": clang_tidy_bin,
        "clang_tidy_version": version_text,
        "config_file": normalize_rel_path(config_file, repo_root) or str(config_file),
        "diff_base": args.diff_base,
        "diff_head": args.diff_head,
        "requested_files": requested_rel_files,
        "analyzed_tus": target_tus,
        "elapsed_seconds": elapsed,
        "counts": {
            "analyzed_tus": len(target_tus),
            "enforced_warnings": len(enforced_warnings),
            "suppressed_unchanged_warnings": len(suppressed_legacy_warnings),
            "compile_errors": len(compile_errors),
            "driver_errors": len(driver_errors),
        },
        "findings_by_check": dict(sorted(by_check.items())),
        "enforced_findings": [asdict(d) for d in enforced_warnings],
        "compile_errors": [asdict(d) for d in compile_errors],
        "driver_errors": driver_errors,
    }
    _write_outputs(log_lines, args.log_file, report_payload, args.report_file)
    return exit_code


if __name__ == "__main__":
    sys.exit(main())
