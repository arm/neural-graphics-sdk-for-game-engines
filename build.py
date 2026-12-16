#!/usr/bin/env python3
#
# SPDX-FileCopyrightText: Copyright 2025-2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
# SPDX-License-Identifier: MIT

"""
Cross-platform build script for Neural Graphics SDK for Game Engines.
Supports Windows, Linux x64, Linux ARM64, and Android builds.
"""

import argparse
import csv
import os
import platform
import re
import shlex
import shutil
import subprocess
import sys
from pathlib import Path


DOCKER_SUPPORTED_BACKENDS = {"vk_linux_x64", "vk_linux_arm", "vk_android_arm"}
MINIMUM_CMAKE_VERSION = (3, 23, 0)
LFS_POINTER_HEADER = b"version https://git-lfs.github.com/spec/v1"


def printf(*args, **kwargs):
    """Print with automatic flushing for proper output ordering in redirected streams."""
    kwargs['flush'] = True
    print(*args, **kwargs)
    sys.stdout.flush()
    sys.stderr.flush()


def get_default_backend():
    """Determine default backend based on host OS and architecture."""
    system = platform.system().lower()
    machine = platform.machine().lower()
    
    if system == "windows":
        return "vk_windows_x64"
    elif system == "linux":
        if machine in ["aarch64", "arm64"]:
            return "vk_linux_arm"
        else:
            return "vk_linux_x64"
    elif system == "darwin":
        return "vk_macos"
    else:
        return "vk_linux_x64"


def get_build_dir(backend, build_type, export_compile_commands=False):
    """Generate a shared Windows build tree or a per-type build tree."""
    if "android" in backend:
        return f"build_android_aarch64/{build_type}"
    elif "linux_arm" in backend:
        return f"build_linux_aarch64/{build_type}"
    elif "linux_x64" in backend:
        return f"build_linux_x64/{build_type}"
    elif "windows" in backend:
        if export_compile_commands:
            return f"build_compile_commands/{build_type}"
        return "build"
    else:
        return f"build_{backend}/{build_type}"


def _extract_explicit_cmake_generator(cmake_args):
    """Return the generator name passed via -G in cmake_args, or None."""
    args_list = list(cmake_args or [])
    generator = None
    i = 0
    while i < len(args_list):
        token = args_list[i]
        if token == "-G":
            if i + 1 < len(args_list):
                generator = args_list[i + 1].strip()
                i += 2
                continue
            return ""
        if token.startswith("-G") and len(token) > 2:
            generator = token[2:].lstrip("=").strip()
        i += 1
    return generator


def _is_multi_config_generator(generator_name):
    """Return True if the CMake generator is multi-configuration."""
    if not generator_name:
        return False
    lowered = generator_name.lower()
    return (
        lowered.startswith("visual studio")
        or lowered == "xcode"
        or "multi-config" in lowered
    )


def _read_cached_cmake_generator(build_dir):
    """Return CMAKE_GENERATOR from an existing CMakeCache.txt if present."""
    cache_file = Path(build_dir) / "CMakeCache.txt"
    try:
        if not cache_file.is_file():
            return None
        for line in cache_file.read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith("CMAKE_GENERATOR:INTERNAL="):
                return line.split("=", 1)[1].strip()
    except OSError:
        return None
    return None


def run_command(cmd, description, cwd=None):
    """Run a command and print it before execution."""
    printf(f"\n{'='*60}")
    printf(f"  {description}")
    printf(f"{'='*60}")
    printf(f"Command:\n")
    printf(f"{' '.join(str(c) for c in cmd)}\n")
    if cwd:
        printf(f"Working directory: {cwd}")
    printf(f"{'='*60}\n")

    result = subprocess.run(cmd, check=False, cwd=cwd)
    if result.returncode != 0:
        printf(f"\nError: Command failed with exit code {result.returncode}")
        sys.exit(result.returncode)
    return result


def _cmake_arg_groups(cmake_args):
    """Group joined or split -D definitions while preserving their tokens."""
    arguments = iter(cmake_args)
    for arg in arguments:
        tokens = [arg]
        definition = arg[2:] if arg.startswith("-D") else None
        if arg == "-D":
            definition = next(arguments, None)
            if definition is not None:
                tokens.append(definition)
        key, separator, value = (definition or "").partition("=")
        yield tokens, key.partition(":")[0] if separator else None, value


def _extract_cmake_var(cmake_args, name):
    """Return the last joined or split -D assignment to name, or None."""
    value = None
    for _, key, assigned_value in _cmake_arg_groups(cmake_args):
        if key == name:
            value = assigned_value
    return value


def _read_cmake_cache_var(build_dir, name):
    cache_file = build_dir / "CMakeCache.txt"
    if cache_file.exists():
        for line in cache_file.read_text(encoding="utf-8").splitlines():
            key, separator, value = line.partition("=")
            if separator and key.partition(":")[0] == name:
                return value
    return None


def _tool_version(command, pattern):
    """Probe a tool without a shell; reject failed, timed-out or unrecognized output."""
    try:
        result = subprocess.run(
            command, capture_output=True, text=True, check=False, timeout=10,
        )
    except (OSError, subprocess.SubprocessError, UnicodeError) as error:
        raise ValueError(f"Cannot run {command[0]}: {error}") from error
    output = result.stdout + result.stderr
    if result.returncode != 0:
        raise ValueError(
            f"{command[0]} exited with code {result.returncode}: {output.strip()}"
        )
    match = re.search(pattern, output)
    if not match:
        raise ValueError(f"Cannot determine the version of {command[0]}: {output.strip()}")
    return tuple(int(part or 0) for part in match.groups())


def _sample_dependency_errors(script_dir):
    """Check dependency roots and materialized paths from the existing fetch manifests."""
    manifest = script_dir / "samples" / "third_party" / "manifest.tsv"
    sparse_manifest = manifest.parent / "sparse.tsv"
    sparse_paths = {}
    with sparse_manifest.open(encoding="utf-8", newline="") as stream:
        rows = csv.DictReader(stream, delimiter="\t")
        if not rows.fieldnames or not {"path", "sparse_paths"}.issubset(rows.fieldnames):
            raise ValueError(f"Invalid sample sparse manifest: {sparse_manifest}")
        for row in rows:
            if not row["path"] or row["sparse_paths"] is None:
                raise ValueError(f"Invalid sample sparse path in {sparse_manifest}")
            sparse_paths[row["path"]] = [
                path for path in row["sparse_paths"].split(";") if path
            ]
    missing = []
    with manifest.open(encoding="utf-8", newline="") as stream:
        rows = csv.DictReader(stream, delimiter="\t")
        if not rows.fieldnames or "path" not in rows.fieldnames:
            raise ValueError(f"Invalid sample dependency manifest: {manifest}")
        for row in rows:
            relative_path = row["path"]
            if not relative_path:
                raise ValueError(f"Missing dependency path in {manifest}")
            dependency = script_dir / relative_path
            required_paths = [dependency] + [
                dependency / path for path in sparse_paths.get(relative_path, [])
            ]
            for required in required_paths:
                if not required.is_dir() or not any(
                    entry.name != ".git" for entry in required.iterdir()
                ):
                    missing.append(required.relative_to(script_dir).as_posix())
                    if required == dependency:
                        break
    return missing


def check_environment(args, script_dir):
    """Fail before build side effects, checking only prerequisites for the selected target."""
    windows_host = platform.system().lower() == "windows"
    errors = []
    cmake_help = (
        'Install CMake 3.23 or later and add its bin directory to PATH:\n'
        '    $env:PATH = "C:\\path\\to\\cmake\\bin;$env:PATH"'
        if windows_host else
        'Install CMake 3.23 or later and add its bin directory to PATH:\n'
        '    export PATH="/path/to/cmake/bin:$PATH"'
    )
    cmake = shutil.which("cmake")
    if cmake is None:
        errors.append(f"CMake not found on PATH. {cmake_help}")
    else:
        try:
            version = _tool_version(
                [cmake, "--version"], r"cmake version (\d+)\.(\d+)(?:\.(\d+))?",
            )
            if version < MINIMUM_CMAKE_VERSION:
                errors.append(f"CMake {'.'.join(map(str, version))} is too old. {cmake_help}")
        except ValueError as error:
            errors.append(f"{error}. {cmake_help}")

    try:
        _, effective_generator, _, _ = resolve_cmake_generator(
            args.backend,
            export_compile_commands=getattr(args, "export_compile_commands", False),
            cmake_args=getattr(args, "cmake_args", None),
        )
    except ValueError as error:
        errors.append(str(error))
        effective_generator = None

    if (effective_generator or "").lower().startswith("ninja"):
        if shutil.which("ninja") is None:
            ninja_help = (
                'Install Ninja and add its directory to PATH:\n'
                '    $env:PATH = "C:\\path\\to\\ninja;$env:PATH"'
                if windows_host else
                'Install Ninja (Debian/Ubuntu: sudo apt-get install ninja-build), '
                'or add it to PATH:\n    export PATH="/path/to/ninja:$PATH"'
            )
            errors.append(f"Ninja not found on PATH. {ninja_help}")

    android_ndk = None
    if "android" in args.backend:
        ndk_help = (
            'Install the Android NDK and point ANDROID_NDK at its root:\n'
            '    $env:ANDROID_NDK = "C:\\path\\to\\android-sdk\\ndk\\28.2.13676358"'
            if windows_host else
            'Install the Android NDK and point ANDROID_NDK at its root:\n'
            '    export ANDROID_NDK="/path/to/android-sdk/ndk/28.2.13676358"'
        )
        raw_ndk = os.environ.get("ANDROID_NDK") or os.environ.get("NDK_ROOT")
        if not raw_ndk:
            errors.append(f"ANDROID_NDK or NDK_ROOT is not set. {ndk_help}")
        else:
            try:
                android_ndk = Path(raw_ndk).expanduser().resolve()
                toolchain = android_ndk / "build" / "cmake" / "android.toolchain.cmake"
                if not android_ndk.is_dir() or not toolchain.is_file():
                    errors.append(
                        f"Invalid Android NDK ({raw_ndk}); toolchain not found: {toolchain}. "
                        f"ANDROID_NDK takes precedence over NDK_ROOT. {ndk_help}"
                    )
            except (OSError, ValueError) as error:
                errors.append(f"Invalid Android NDK ({raw_ndk}): {error}. {ndk_help}")

        if args.build_samples:
            java_help = (
                'Install JDK 21 and set JAVA_HOME to its root (not its bin directory):\n'
                '    $env:JAVA_HOME = "C:\\path\\to\\jdk21"'
                if windows_host else
                'Install JDK 21 and set JAVA_HOME to its root (not its bin directory):\n'
                '    export JAVA_HOME="/path/to/jdk21"'
            )
            java_home = os.environ.get("JAVA_HOME")
            if not java_home:
                errors.append(f"JAVA_HOME is not set for Android samples. {java_help}")
            else:
                try:
                    java_bin = Path(java_home) / "bin"
                    for tool, pattern in (
                        ("java", r'(?:java|openjdk) version "(\d+)(?:\.(\d+))?(?:\.(\d+))?'),
                        ("javac", r"javac (\d+)(?:\.(\d+))?(?:\.(\d+))?"),
                    ):
                        executable = java_bin / (f"{tool}.exe" if windows_host else tool)
                        if not executable.is_file():
                            errors.append(f"JDK executable not found: {executable}. {java_help}")
                        elif _tool_version([str(executable), "-version"], pattern)[0] < 21:
                            errors.append(f"{executable} requires version 21 or later. {java_help}")
                except (OSError, ValueError) as error:
                    errors.append(f"{error}. {java_help}")

    if args.build_samples:
        sample_help = (
            "powershell -ExecutionPolicy Bypass -File samples\\scripts\\fetch_sample_dependencies.ps1"
            if windows_host else
            "bash samples/scripts/fetch_sample_dependencies.sh"
        )
        try:
            missing = _sample_dependency_errors(script_dir)
            if missing:
                errors.append(
                    "Sample dependencies are missing or empty:\n    "
                    + "\n    ".join(missing) + f"\nFetch them from the SDK root:\n    {sample_help}"
                )
        except (OSError, ValueError) as error:
            errors.append(f"Cannot check sample dependencies: {error}. Run:\n    {sample_help}")

    # Only inspect build inputs, not unrelated LFS archives or generated outputs.
    payloads = sorted((script_dir / "sdk" / "src" / "backends" / "vk" / "data_graphs").rglob("*.vgf"))
    suffix = ".exe" if windows_host else ""
    payloads.extend(
        script_dir / "sdk" / "tools" / "binary_store" / f"{name}{suffix}"
        for name in ("FidelityFX_SC", "glslangValidator", "Model_Parser")
    )
    pointers = []
    for payload in payloads:
        try:
            with payload.open("rb") as stream:
                if stream.readline(len(LFS_POINTER_HEADER) + 2).rstrip(b"\r\n") == LFS_POINTER_HEADER:
                    pointers.append(str(payload.relative_to(script_dir)))
        except OSError as error:
            errors.append(f"Cannot read build payload {payload}: {error}. Restore this SDK dependency.")
    if pointers:
        errors.append(
            "Unfetched Git LFS pointer files:\n    " + "\n    ".join(pointers)
            + "\nDownload binary payloads from the SDK root:\n"
            "    git lfs install\n    git lfs pull\n"
            "    git submodule foreach --recursive git lfs pull"
        )

    if errors:
        printf(f"\nEnvironment preflight failed ({len(errors)} issue(s)):")
        for error in errors:
            printf(f"\nError: {error}")
        sys.exit(1)
    printf(f"\nEnvironment preflight passed for {args.backend}.")
    return android_ndk


def resolve_output_root(cmake_args, base_dir):
    """Resolve the Docker output root for this invocation against the checkout."""
    raw = _extract_cmake_var(cmake_args, "FFX_OUTPUT_ROOT")
    if not raw:
        resolved = (base_dir / "bin").resolve()
    else:
        candidate = Path(raw)
        if not candidate.is_absolute():
            candidate = base_dir / candidate
        resolved = candidate.resolve()
    # Host Docker preflight runs before CMake and remaps external roots to /ffx_output_root,
    # so enforce the same CMake list-separator restriction on the host path before mkdir/mounting.
    if ";" in (raw or "") or ";" in str(resolved):
        printf(
            "Error: FFX_OUTPUT_ROOT must not contain ';' because CMake treats semicolons "
            f"as list separators: {raw or resolved}"
        )
        sys.exit(1)
    return resolved


def build_android_samples(args, script_dir, output_root):
    """Build Android samples using generate.py + Gradle.

    Called automatically from build() when --build-samples is used with an
    Android backend.  The two steps (Gradle project generation + Gradle build)
    are hidden from the user — they just pass --build-samples and both happen.
    """
    samples_dir = script_dir / "samples"
    gradle_dir = samples_dir / "build" / "android_gradle"

    # Wipe stale Gradle project to avoid cached cmake/ninja paths from a previous build.
    if gradle_dir.exists():
        shutil.rmtree(gradle_dir)

    generate_cmd = [
        sys.executable,
        str(samples_dir / "scripts" / "generate.py"),
        "android",
        "--ffx-output-root",
        output_root.as_posix(),
    ]

    # generate.py uses relative paths so it must run from samples/
    run_command(
        generate_cmd,
        "Generating Android Gradle project",
        cwd=str(samples_dir),
    )

    build_type_lower = args.build_type.lower()
    if build_type_lower == "debug":
        gradle_task = "assembleDebug"
    elif build_type_lower == "relwithdebinfo":
        gradle_task = "assembleRelWithDebInfo"
    else:
        gradle_task = "assembleRelease"

    if platform.system() == "Windows":
        # cmd /c is needed because .bat files are not directly executable by CreateProcess.
        gradlew_cmd = ["cmd", "/c", str(gradle_dir / "gradlew.bat"), "clean", gradle_task]
    else:
        gradlew_path = gradle_dir / "gradlew"
        # Ensure execute permission (generate.py may not set it).
        gradlew_path.chmod(gradlew_path.stat().st_mode | 0o111)
        gradlew_cmd = [str(gradlew_path), "clean", gradle_task]

    run_command(
        gradlew_cmd,
        f"Building Android samples ({gradle_task})",
        cwd=str(gradle_dir),
    )

    printf(f"\nAndroid samples build completed!")
    printf(f"APK: {gradle_dir}/app/build/outputs/apk/")
    printf("")
    printf("To install and run on a connected device:")
    apk_type = "debug" if build_type_lower == "debug" else "release"
    printf(f"  adb install {gradle_dir}/app/build/outputs/apk/{apk_type}/vulkan_samples-{apk_type}.apk")
    printf("")
    printf("If assets/shaders were not synced automatically (no device connected during build):")
    printf(f"  adb push {samples_dir}/assets/scenes/sponza "
           "/sdcard/Android/data/com.khronos.vulkan_samples/files/assets/scenes/sponza")
    printf(f"  adb push {samples_dir}/assets/fonts "
           "/sdcard/Android/data/com.khronos.vulkan_samples/files/assets/fonts")
    printf(f"  adb push {samples_dir}/shaders "
           "/sdcard/Android/data/com.khronos.vulkan_samples/files/shaders")
    printf("  adb shell \"chmod -R 777 /sdcard/Android/data/com.khronos.vulkan_samples/files/assets\"")
    printf("  adb shell \"chmod -R 777 /sdcard/Android/data/com.khronos.vulkan_samples/files/shaders\"")
    printf("  adb shell am start-activity -n com.khronos.vulkan_samples/"
           "com.khronos.vulkan_samples.SampleLauncherActivity -e sample nss")


def image_exists(image_name):
    """Check if a Docker image exists locally."""
    result = subprocess.run(
        ["docker", "image", "inspect", image_name],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=False,
    )
    return result.returncode == 0


def ensure_docker_image(args, script_dir):
    """Ensure Docker image exists or rebuild when requested."""
    dockerfile_path = Path(args.dockerfile)
    if not dockerfile_path.is_absolute():
        dockerfile_path = script_dir / dockerfile_path

    if not dockerfile_path.exists():
        printf(f"Error: Dockerfile not found: {dockerfile_path}")
        sys.exit(1)

    should_build = args.docker_rebuild or not image_exists(args.docker_image)
    if should_build:
        reason = "Rebuilding" if args.docker_rebuild else "Building"
        printf(f"{reason} Docker image: {args.docker_image}")
        docker_build_cmd = [
            "docker", "build",
            "-f", str(dockerfile_path),
            "-t", args.docker_image,
            str(script_dir),
        ]
        run_command(docker_build_cmd, f"Docker image build ({args.docker_image})")


def _strip_cmake_var(cmake_args, name):
    """Remove joined or split -D assignments to name, preserving other tokens."""
    return [
        token
        for tokens, key, _ in _cmake_arg_groups(cmake_args)
        if key != name
        for token in tokens
    ]


def get_docker_inner_command(args, cmake_args_override=None):
    """Build command arguments for invoking this script inside Docker."""
    inner_cmd = [
        "python3", "build.py",
        "--build-type", args.build_type,
        "--backend", args.backend,
    ]

    if args.jobs:
        inner_cmd.extend(["--jobs", str(args.jobs)])
    if args.android_api:
        inner_cmd.extend(["--android-api", str(args.android_api)])
    if args.vulkan_lib:
        inner_cmd.extend(["--vulkan-lib", args.vulkan_lib])
    if args.clean:
        inner_cmd.append("--clean")
    if args.build_samples:
        inner_cmd.append("--build-samples")
    if getattr(args, "check_env", False):
        inner_cmd.append("--check-env")
    if getattr(args, "export_compile_commands", False):
        inner_cmd.append("--export-compile-commands")
    if getattr(args, "configure_only", False):
        inner_cmd.append("--configure-only")
    effective_cmake_args = args.cmake_args if cmake_args_override is None else cmake_args_override
    inner_cmd.extend(f"--cmake-arg={arg}" for arg in effective_cmake_args)

    return inner_cmd


def get_container_workspace_path(host_workspace_path):
    """Compute container workspace path from current host workspace path."""
    if platform.system().lower() == "windows":
        workspace_name = Path(host_workspace_path).name or "workspace"
        return f"/{workspace_name}"

    return host_workspace_path


def ensure_linux_workspace_permissions(args, script_dir, host_mount, container_mount):
    """Repair ownership of existing output paths when needed on Linux hosts."""
    if platform.system().lower() != "linux":
        return

    uid = os.getuid()
    gid = os.getgid()
    target_build_dir = script_dir / get_build_dir(
        args.backend,
        args.build_type,
        export_compile_commands=getattr(args, "export_compile_commands", False),
    )
    candidate_paths = [target_build_dir, script_dir / "bin"]

    paths_to_fix = []
    for path in candidate_paths:
        if not path.exists():
            continue
        try:
            owner_uid = path.stat().st_uid
            if owner_uid != uid:
                paths_to_fix.append(path)
        except OSError:
            continue

    if not paths_to_fix:
        return

    relative_paths = [str(path.relative_to(script_dir)) for path in paths_to_fix]
    quoted_targets = " ".join(shlex.quote(p) for p in relative_paths)
    repair_cmd = (
        f"cd {shlex.quote(container_mount)} && "
        f"chown -R {uid}:{gid} {quoted_targets}"
    )

    docker_fix_cmd = [
        "docker", "run", "--rm",
        "-v", f"{host_mount}:{container_mount}",
        "-w", container_mount,
        args.docker_image,
        "sh", "-c", repair_cmd,
    ]
    run_command(docker_fix_cmd, "Repairing ownership of existing build artifacts")


def build_with_docker(args):
    """Execute build inside Docker container."""
    if args.backend not in DOCKER_SUPPORTED_BACKENDS:
        printf(
            "Error: Docker mode supports only vk_linux_x64, vk_linux_arm, vk_android_arm. "
            f"Got: {args.backend}"
        )
        sys.exit(1)

    if shutil.which("docker") is None:
        printf("Error: Docker CLI not found. Please install Docker and ensure it is in PATH.")
        sys.exit(1)

    script_dir = Path(__file__).parent.resolve()
    host_mount = str(script_dir)
    if platform.system().lower() == "windows":
        host_mount = host_mount.replace("\\", "/")

    container_mount = get_container_workspace_path(host_mount)
    if getattr(args, "check_env", False):
        if not image_exists(args.docker_image):
            printf(
                f"Error: Docker image {args.docker_image} is not available locally. "
                "Run a normal build.py --docker invocation to prepare the image, "
                "then repeat --docker --check-env. No image was built or pulled."
            )
            sys.exit(1)
        docker_check_cmd = [
            "docker", "run", "--rm", "--pull=never",
            "--mount", f"type=bind,src={host_mount},dst={container_mount},readonly",
            "-w", container_mount, args.docker_image,
            *get_docker_inner_command(args),
        ]
        run_command(docker_check_cmd, f"Checking container environment for {args.backend}")
        return

    host_output_root = resolve_output_root(args.cmake_args, script_dir)

    ensure_docker_image(args, script_dir)
    ensure_linux_workspace_permissions(args, script_dir, host_mount, container_mount)

    docker_run_cmd = [
        "docker", "run", "--rm",
        "-v", f"{host_mount}:{container_mount}",
        "-w", container_mount,
    ]

    try:
        host_output_root.mkdir(parents=True, exist_ok=True)
    except PermissionError as error:
        printf(
            f"Error: Cannot create Docker output directory {host_output_root}: {error}. "
            "Grant the current user access or select another FFX_OUTPUT_ROOT."
        )
        sys.exit(1)
    if platform.system().lower() == "linux" and not os.access(host_output_root, os.W_OK | os.X_OK):
        printf(
            f"Error: Docker output directory {host_output_root} is not writable by the current user. "
            "Fix its permissions or select another FFX_OUTPUT_ROOT with --cmake-arg."
        )
        sys.exit(1)
    try:
        rel_output = host_output_root.relative_to(script_dir)
        container_output_root = (
            f"{container_mount}/{rel_output.as_posix()}"
            if rel_output.as_posix() != "."
            else container_mount
        )
    except ValueError:
        container_output_root = "/ffx_output_root"
        docker_run_cmd.extend(["-v", f"{host_output_root.as_posix()}:{container_output_root}"])
    docker_cmake_args = _strip_cmake_var(args.cmake_args, "FFX_OUTPUT_ROOT")
    docker_cmake_args.append(f"-DFFX_OUTPUT_ROOT={container_output_root}")

    if platform.system().lower() == "linux":
        primary_gid = os.getgid()
        docker_run_cmd.extend([
            "--user", f"{os.getuid()}:{primary_gid}",
            "-e", f"HOME={container_mount}",
        ])
        for group_id in sorted(set(os.getgroups()) - {primary_gid}):
            docker_run_cmd.extend(["--group-add", str(group_id)])

    docker_run_cmd.append(args.docker_image)
    docker_run_cmd.extend(get_docker_inner_command(args, cmake_args_override=docker_cmake_args))

    run_command(docker_run_cmd, f"Docker build for {args.backend} {args.build_type}")
    printf(f"Output binaries: {host_output_root}")


def resolve_cmake_generator(backend, *, export_compile_commands=False, cmake_args=None):
    """Resolve effective CMake generator settings and validate compile-database compatibility."""
    extra_args = list(cmake_args or [])
    windows_backend = "windows" in backend
    explicit_generator = _extract_explicit_cmake_generator(extra_args)
    if explicit_generator == "":
        raise ValueError("-G in --cmake-arg / --cmake-args requires a generator name.")

    if explicit_generator is not None:
        effective_generator = explicit_generator
    elif "android" in backend or "linux" in backend:
        effective_generator = "Ninja"
    elif windows_backend:
        if export_compile_commands:
            effective_generator = "Ninja"
        elif platform.system().lower() == "windows":
            effective_generator = "Visual Studio"
        else:
            effective_generator = None
    else:
        effective_generator = None

    uses_multi_config = _is_multi_config_generator(effective_generator)
    uses_visual_studio = bool(
        effective_generator and effective_generator.lower().startswith("visual studio")
    )
    if export_compile_commands and (
        uses_visual_studio or (effective_generator or "").lower() == "xcode"
    ):
        raise ValueError(
            f"--export-compile-commands is not supported by CMake generator "
            f"'{effective_generator}'. Use Ninja or omit the incompatible -G override."
        )
    return explicit_generator, effective_generator, uses_multi_config, uses_visual_studio


def build_cmake_configure_command(
    source_dir,
    build_dir,
    backend,
    build_type,
    *,
    cmake_executable="cmake",
    include_source_dir=False,
    build_samples=False,
    export_compile_commands=False,
    cmake_args=None,
    android_api=None,
    vulkan_lib=None,
    android_ndk=None,
    use_cross_toolchain=True,
):
    """Assemble the canonical CMake configure argv shared by SDK builds and static analysis."""
    extra_args = list(cmake_args or [])

    explicit_generator, effective_generator, uses_multi_config, uses_visual_studio = (
        resolve_cmake_generator(
            backend,
            export_compile_commands=export_compile_commands,
            cmake_args=extra_args,
        )
    )
    windows_backend = "windows" in backend
    resolved_source_dir = Path(source_dir)

    cmake_configure = [str(cmake_executable)]
    if include_source_dir:
        cmake_configure.extend(["-S", str(resolved_source_dir)])

    if explicit_generator is None:
        if "android" in backend or "linux" in backend:
            cmake_configure.extend(["-G", "Ninja"])
        elif platform.system().lower() == "windows" and windows_backend:
            if effective_generator == "Ninja":
                cmake_configure.extend(["-G", "Ninja"])
            else:
                cmake_configure.extend(["-A", "x64"])
    elif (
        uses_visual_studio
        and platform.system().lower() == "windows"
        and windows_backend
        and not any(a == "-A" or a.startswith("-A") for a in extra_args)
    ):
        cmake_configure.extend(["-A", "x64"])

    cmake_configure.extend(["-B", str(build_dir)])
    cmake_configure.append(f"-DFFX_API_BACKEND={backend}")

    if not uses_multi_config:
        cmake_configure.append(f"-DCMAKE_BUILD_TYPE={build_type}")
    cmake_configure.append("-DFFX_FSR3_AS_LIBRARY=OFF")
    if export_compile_commands:
        cmake_configure.append("-DCMAKE_EXPORT_COMPILE_COMMANDS=ON")

    cmake_configure.append("-DFFX_BUILD_AS_DLL=OFF" if build_samples else "-DFFX_BUILD_AS_DLL=ON")

    # Include samples in the CMake build tree (non-Android only).
    # Android samples use a separate Gradle-based build invoked after the SDK.
    if "android" not in backend and _extract_cmake_var(extra_args, "FFX_BUILD_SAMPLES") is None:
        cmake_configure.append(f"-DFFX_BUILD_SAMPLES={'ON' if build_samples else 'OFF'}")

    if "android" in backend:
        resolved_ndk = android_ndk or os.environ.get("ANDROID_NDK") or os.environ.get("NDK_ROOT")
        if not resolved_ndk:
            raise ValueError("ANDROID_NDK or NDK_ROOT environment variable not set")
        resolved_ndk_path = (
            resolved_ndk
            if isinstance(resolved_ndk, Path)
            else Path(os.path.abspath(resolved_ndk))
        )

        api_level = android_api or "33"
        cmake_configure.extend([
            "-DANDROID_ABI=arm64-v8a",
            f"-DANDROID_PLATFORM=android-{api_level}",
            f"-DANDROID_NDK={resolved_ndk_path}",
            f"-DCMAKE_TOOLCHAIN_FILE={resolved_ndk_path / 'build' / 'cmake' / 'android.toolchain.cmake'}",
        ])
    elif backend == "vk_linux_arm":
        if use_cross_toolchain and not any("CMAKE_TOOLCHAIN_FILE" in a for a in extra_args):
            toolchain_file = resolved_source_dir / "aarch64_toolchain.cmake"
            cmake_configure.append(f"-DCMAKE_TOOLCHAIN_FILE={toolchain_file}")

        if vulkan_lib:
            cmake_configure.append(f"-DCMAKE_PREFIX_PATH={vulkan_lib}")

    # On Linux with samples, default to Direct-to-Display (no X11/XCB/Wayland libs needed).
    # Users can override via --cmake-args="-DVKB_WSI_SELECTION=XCB" (or XLIB/WAYLAND).
    if build_samples and "linux" in backend:
        if not any("VKB_WSI_SELECTION" in a for a in extra_args):
            cmake_configure.append("-DVKB_WSI_SELECTION=D2D")

    if extra_args:
        cmake_configure.extend(extra_args)

    return cmake_configure


def build_native(args):
    """Execute the build process."""
    # Validate: --build-samples requires static SDK libraries
    if args.build_samples:
        if any("-DFFX_BUILD_AS_DLL=ON" in a for a in args.cmake_args):
            printf("\nError: --build-samples is incompatible with -DFFX_BUILD_AS_DLL=ON.")
            printf("  Static-library mode is set automatically when --build-samples is used.")
            sys.exit(1)

    script_dir = Path(__file__).parent.resolve()
    export_compile_commands = getattr(args, "export_compile_commands", False)
    configure_only = getattr(args, "configure_only", False)
    try:
        explicit_generator, effective_generator, uses_multi_config, uses_visual_studio = (
            resolve_cmake_generator(
                args.backend,
                export_compile_commands=export_compile_commands,
                cmake_args=args.cmake_args,
            )
        )
    except ValueError as exc:
        printf(f"Error: {exc}")
        sys.exit(1)

    android_ndk = check_environment(args, script_dir)
    if getattr(args, "check_env", False):
        return

    build_dir = script_dir / get_build_dir(
        args.backend,
        args.build_type,
        export_compile_commands=export_compile_commands,
    )
    remove_entire_tree_on_clean = not uses_multi_config
    
    # Clean build if requested
    if args.clean:
        if build_dir.exists():
            printf(f"Cleaning build directory: {build_dir}")
            
            # Remove CMake-specific files/folders
            cmake_files_dir = build_dir / "CMakeFiles"
            cmake_cache_file = build_dir / "CMakeCache.txt"
            
            if cmake_files_dir.exists():
                printf(f"  Removing CMakeFiles directory...")
                shutil.rmtree(cmake_files_dir)
            
            if cmake_cache_file.exists():
                printf(f"  Removing CMakeCache.txt...")
                cmake_cache_file.unlink()
            
            if remove_entire_tree_on_clean:
                printf(f"  Removing entire build directory...")
                shutil.rmtree(build_dir)
                printf(f"Build directory cleaned")
        else:
            printf(f"Build directory does not exist, skipping clean: {build_dir}")

    cached_generator = _read_cached_cmake_generator(build_dir)
    if cached_generator:
        if explicit_generator is not None and cached_generator != explicit_generator:
            printf(
                f"Error: Existing CMake cache in {build_dir} uses generator '{cached_generator}', "
                f"which is incompatible with '{explicit_generator}'. Pass --clean to reconfigure."
            )
            sys.exit(1)
        if explicit_generator is None:
            if effective_generator == "Ninja" and cached_generator != "Ninja":
                printf(
                    f"Error: Existing CMake cache in {build_dir} uses generator '{cached_generator}', "
                    "which is incompatible with Ninja. Pass --clean to reconfigure."
                )
                sys.exit(1)
            if uses_visual_studio and not cached_generator.lower().startswith("visual studio"):
                printf(
                    f"Error: Existing CMake cache in {build_dir} uses generator '{cached_generator}', "
                    "which is incompatible with the Visual Studio generator. Pass --clean to reconfigure."
                )
                sys.exit(1)
    
    # Create build directory
    build_dir.mkdir(parents=True, exist_ok=True)
    
    is_native_linux_arm = (
        platform.system().strip().lower() == "linux"
        and platform.machine().strip().lower() in {"aarch64", "arm64"}
    )
    if "android" in args.backend:
        if android_ndk is None:
            raw_ndk = os.environ.get("ANDROID_NDK") or os.environ.get("NDK_ROOT")
            if not raw_ndk:
                printf("Error: ANDROID_NDK or NDK_ROOT environment variable not set")
                sys.exit(1)
            android_ndk = Path(os.path.abspath(raw_ndk))
        # Ensure Gradle sub-builds (e.g. GamesDK) inherit the same NDK selection.
        os.environ["ANDROID_NDK"] = str(android_ndk)
        os.environ["ANDROID_NDK_HOME"] = str(android_ndk)
        os.environ["NDK_ROOT"] = str(android_ndk)

    try:
        cmake_configure = build_cmake_configure_command(
            script_dir,
            build_dir,
            args.backend,
            args.build_type,
            build_samples=args.build_samples,
            export_compile_commands=export_compile_commands,
            cmake_args=args.cmake_args,
            android_api=getattr(args, "android_api", None),
            vulkan_lib=getattr(args, "vulkan_lib", None),
            android_ndk=android_ndk,
            use_cross_toolchain=not is_native_linux_arm,
        )
    except ValueError as exc:
        printf(f"Error: {exc}")
        sys.exit(1)

    # Run CMake configure
    run_command(cmake_configure, f"Configuring {args.backend} {args.build_type}")

    if configure_only:
        printf(f"\nCMake configure completed successfully!")
        printf(f"Build directory: {build_dir}")
        if export_compile_commands:
            printf(f"Compilation database: {build_dir / 'compile_commands.json'}")
        return

    resolved_output_root = _read_cmake_cache_var(build_dir, "FFX_OUTPUT_ROOT")
    if not resolved_output_root or not Path(resolved_output_root).is_absolute():
        printf(
            "Error: CMake did not provide an absolute FFX_OUTPUT_ROOT in "
            f"{build_dir / 'CMakeCache.txt'}"
        )
        sys.exit(1)
    output_root = Path(resolved_output_root)

    # Prepare CMake build command
    cmake_build = [
        "cmake",
        "--build", str(build_dir),
        "--verbose",
        "--config", args.build_type
    ]
    if args.clean and not remove_entire_tree_on_clean:
        cmake_build.append("--clean-first")
    
    # Add parallel jobs
    if args.jobs:
        if "android" in args.backend:
            cmake_build.extend(["--parallel", str(args.jobs)])
        else:
            cmake_build.extend(["--parallel", str(args.jobs)])
            if platform.system().lower() == "windows" and uses_visual_studio:
                cmake_build.extend(["--", f"/p:CL_MPcount={args.jobs}"])
            else:
                cmake_build.extend(["--", f"-j{args.jobs}"])
    
    # Run CMake build
    run_command(cmake_build, f"Building {args.backend} {args.build_type}")

    printf(f"\nSDK build completed successfully!")
    printf(f"Build directory: {build_dir}")
    printf(f"Output binaries: {output_root}")

    # Android samples: two-step separate build after SDK
    if args.build_samples and "android" in args.backend:
        build_android_samples(args, script_dir, output_root)


def main():
    """Main entry point."""
    parser = argparse.ArgumentParser(
        description="Cross-platform build script for Neural Graphics SDK for Game Engines.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""
Examples:
  # Run with default values (auto-detects backend based on host OS)
  python build.py
  # On Linux x64, equivalent to:
  #   python build.py --build-type=Release --backend=vk_linux_x64
  # On Windows x64, equivalent to:
  #   python build.py --build-type=Release --backend=vk_windows_x64
  
Some common build examples:
  Windows:   python build.py -t Debug -b vk_windows_x64
  Linux x64: python build.py -t Release -b vk_linux_x64
  Linux arm: python build.py -t Release -b vk_linux_arm --vulkan-lib=[path/to/vulkan/lib/for/aarch64]
  Android:   python build.py -t Debug -b vk_android_arm

  # Check prerequisites without configuring, building or cleaning
  python build.py --check-env -b vk_android_arm --build-samples

  With samples:
    Fetch sample dependencies first:
    Windows:   powershell -ExecutionPolicy Bypass -File samples/scripts/fetch_sample_dependencies.ps1
    Linux:     bash samples/scripts/fetch_sample_dependencies.sh
  Windows:   python build.py -t Debug -b vk_windows_x64 --build-samples
  Linux x64: python build.py -t Release -b vk_linux_x64 --build-samples
  Android:   python build.py -t Release -b vk_android_arm --build-samples

More custom examples:
  # Basic usage with named arguments
  python build.py --build-type=Debug --backend=vk_android_arm
  python build.py -t Release -b vk_linux_x64
  
  # With additional CMake options
  python build.py -t Release -b vk_linux_x64 --cmake-args="-DFFX_FSR3_AS_LIBRARY=OFF"
  python build.py -t Debug -b vk_android_arm --cmake-args="-DFFX_BUILD_AS_DLL=ON"
  python build.py -t Release -b vk_linux_x64 --cmake-args="-DFFX_API_AS_DLL=OFF -DFFX_FSR3_AS_LIBRARY=OFF"
  
  # With parallel jobs
  python build.py --build-type=RelWithDebInfo --backend=vk_windows_x64 --jobs=8
  python build.py -t Release -b vk_linux_x64 -j 4
  
  # Incremental build (default behavior)
  python build.py -t Release -b vk_linux_x64
  python build.py -t Debug -b vk_android_arm
  
  # Clean build (Windows: reset cache and clean selected configuration;
  # other targets: remove the selected build directory and CMake cache)
  python build.py --clean -t Release -b vk_linux_x64
  python build.py -t Debug -b vk_android_arm --clean
  
  # Combined example with all options
  python build.py --clean -t Release -b vk_linux_x64 -j 8 --cmake-args="-DFFX_API_AS_DLL=OFF"

  # Build SDK + samples together (Windows)
  python build.py -t Debug -b vk_windows_x64 --build-samples

  # Build SDK + samples together (Linux)
  # Select WSI backend via VKB_WSI_SELECTION:
  #   XCB (X11) | XLIB (X11) | WAYLAND | D2D (Direct-to-Display, VK_KHR_DISPLAY, default)
  python build.py -t Release -b vk_linux_x64 --build-samples
  python build.py -t Release -b vk_linux_x64 --build-samples --cmake-args="-DVKB_WSI_SELECTION=XCB"

  # Build SDK + Android samples
  # JDK 21 is required
  $env:NDK_ROOT="path/to/ndk"
  python build.py --clean -t Release -b vk_android_arm --build-samples

Docker examples:
    # Build Linux x64 on Linux or Windows host via Docker
    python build.py --docker -t Release -b vk_linux_x64

    # Build Linux ARM64 using Docker image (auto-build image when missing)
    python build.py --docker -t Release -b vk_linux_arm

    # Build Android ARM64 in Docker with specific API level
    python build.py --docker -t Debug -b vk_android_arm --android-api 33

    # Force Docker image rebuild from Dockerfile before build
    python build.py --docker --docker-rebuild -b vk_linux_x64

Available backends:
  vk_windows_x64    - Windows x64 (Vulkan)
  vk_linux_x64      - Linux x64 (Vulkan)
  vk_linux_arm      - Linux ARM64/aarch64 (Vulkan, requires toolchain)
  vk_android_arm    - Android ARM64 (Vulkan, requires ANDROID_NDK)

Build output:
  Build artifacts are located in: bin/
  Windows uses one shared build/ tree; --build-type selects its configuration.
  Linux/Android use: build_<target-os>_<target-architecture>/<BuildType>/
        """
    )
    
    # Named arguments
    parser.add_argument(
        "--build-type", "-t",
        dest="build_type",
        choices=["Debug", "Release", "RelWithDebInfo"],
        default="Release",
        help="Build type (default: Release)"
    )
    
    parser.add_argument(
        "--backend", "-b",
        dest="backend",
        default=get_default_backend(),
        help=f"Backend (default: auto-detect, currently: {get_default_backend()})"
    )
    
    parser.add_argument(
        "--jobs", "-j",
        type=int,
        help="Number of parallel jobs (default: system default)"
    )
    
    parser.add_argument(
        "--android-api",
        type=str,
        help="Android API level (default: 33)"
    )
    
    parser.add_argument(
        "--vulkan-lib",
        type=str,
        help="Path to Vulkan library for aarch64 Linux builds"
    )

    parser.add_argument(
        "--build-samples",
        action="store_true",
        default=False,
        dest="build_samples",
        help="Also build the Sample code together with the SDK. Fetch sample dependencies first with samples/scripts/fetch_sample_dependencies.ps1 or .sh."
    )

    parser.add_argument(
        "--clean",
        action="store_true",
        default=False,
        help="Reset CMake cache and clean selected configuration for multi-config generators; remove the selected single-config build directory"
    )

    parser.add_argument(
        "--export-compile-commands",
        action="store_true",
        default=False,
        dest="export_compile_commands",
        help="Generate compile_commands.json using a single-config Ninja build tree"
    )

    parser.add_argument(
        "--configure-only",
        action="store_true",
        default=False,
        dest="configure_only",
        help="Run CMake configuration without compiling targets"
    )
    parser.add_argument(
        "--check-env",
        action="store_true",
        help="Check target prerequisites without configuring, building or cleaning; with --docker, check an existing local image using a read-only checkout"
    )
    
    parser.add_argument(
        "--cmake-args",
        type=str,
        help='Additional CMake arguments as a space-separated string (e.g., --cmake-args="-DFFX_API_AS_DLL=OFF -DFFX_FSR3_AS_LIBRARY=OFF")'
    )
    parser.add_argument(
        "--cmake-arg",
        action="append",
        default=[],
        help="One exact CMake argument, appended after --cmake-args; repeat for multiple arguments or values containing spaces (use --cmake-arg=-DNAME=value)"
    )

    parser.add_argument(
        "--docker",
        action="store_true",
        default=False,
        help="Run build in Docker (supported backends: vk_linux_x64, vk_linux_arm, vk_android_arm)"
    )

    parser.add_argument(
        "--docker-image",
        type=str,
        default="ngsdk-build:latest",
        help="Docker image name/tag to use for --docker builds (default: ngsdk-build:latest)"
    )

    parser.add_argument(
        "--dockerfile",
        type=str,
        default="Dockerfile",
        help="Dockerfile path used to build image when needed (default: Dockerfile)"
    )

    parser.add_argument(
        "--docker-rebuild",
        action="store_true",
        default=False,
        help="Rebuild Docker image before --docker build"
    )
    
    args = parser.parse_args()
    
    # Parse cmake_args string into a list
    if args.cmake_args:
        args.cmake_args = args.cmake_args.split()
    else:
        args.cmake_args = []
    args.cmake_args.extend(args.cmake_arg)
    
    printf(f"Neural Graphics SDK for Game Engines Build Script")
    printf(f"   Build Type: {args.build_type}")
    printf(f"   Backend:    {args.backend}")
    printf(f"   Host OS:    {platform.system()} {platform.machine()}")
    printf(f"   Clean:      {'Yes (full rebuild)' if args.clean else 'No (incremental build)'}")
    printf(f"   Jobs:       {args.jobs if args.jobs else 'Auto (system default)'}")
    printf(f"   Docker:     {'Yes' if args.docker else 'No'}")
    printf(f"   Build Samples:  {'Yes' if args.build_samples else 'No'}")

    if args.docker:
        build_with_docker(args)
    else:
        build_native(args)


if __name__ == "__main__":
    main()
