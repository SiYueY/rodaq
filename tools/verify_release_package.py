#!/usr/bin/env python3
"""Release Package Staging, Relocated SDK & Isolated OOT Plugin Replay, and Installed ROS 2 -> MCAP Verification."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import re
import shlex
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
BUILD_DIR = REPO_ROOT / "build" / "s1"
WEB_DIST_DIR = REPO_ROOT / "web" / "dist"
OUT_DIR = REPO_ROOT / "build" / "s7-qualification"
RELEASE_NAME = ""
VERSION_PATTERN = r"(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*)"
RELEASE_NAME_PATTERN = rf"rodaq-(?P<version>{VERSION_PATTERN})-linux-(?P<arch>amd64|arm64)-(?P<ros>humble|jazzy)"
ROS_DISTRO = "humble"
ARCH = ""
HOST_ARCHITECTURES = {"x86_64": "amd64", "aarch64": "arm64"}
ELF_MACHINES = {"amd64": "Advanced Micro Devices X86-64", "arm64": "AArch64"}
ROS_DOMAIN_ID = 53
BUILD_JOBS = 2
DROGON_SOURCE: Path | None = None
JSON_LICENSE: Path | None = None
DROGON_BUILD_DIR: Path | None = None
WEB_SOURCE_DIR = REPO_ROOT / "web"
EXTERNAL_PUBLISHER = False
EXPORT_MCAP: Path | None = None
BUILD_EVIDENCE: dict = {}


def native_architecture() -> str:
    arch = HOST_ARCHITECTURES.get(platform.machine())
    if platform.system() != "Linux" or arch is None:
        raise RuntimeError("Unsupported native release host")
    return arch


def project_release_name(ros_distro: str, source: Path = REPO_ROOT / "CMakeLists.txt",
                         *, arch: str | None = None) -> str:
    """The CMake project declaration is the sole version authority."""
    version = re.search(
        rf"^\s*project\(RoDAQ\s+VERSION\s+({VERSION_PATTERN})(?=\s|\))",
        source.read_text(encoding="utf-8"), re.MULTILINE,
    )
    arch = native_architecture() if arch is None else arch
    if version is None or ros_distro not in ("humble", "jazzy") or arch not in ELF_MACHINES:
        raise RuntimeError("Cannot determine a valid RoDAQ release name")
    return f"rodaq-{version.group(1)}-linux-{arch}-{ros_distro}"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def extract_release(tarball: Path, destination: Path) -> None:
    """Extract only a trusted RoDAQ archive with its single expected root."""
    if not re.fullmatch(RELEASE_NAME_PATTERN, RELEASE_NAME):
        raise RuntimeError("Invalid release archive name")
    with tarfile.open(tarball, "r:gz") as tf:
        members = tf.getmembers()
        names = set()
        for member in members:
            parts = member.name.split("/")
            if (parts[0] != RELEASE_NAME or any(part in ("", ".", "..") for part in parts)
                    or member.name in names
                    or member.type not in (tarfile.REGTYPE, tarfile.AREGTYPE, tarfile.DIRTYPE)
                    or member.mode & 0o7000 or "\\" in member.name):
                raise RuntimeError(f"Invalid release archive entry: {member.name!r}")
            names.add(member.name)
        if RELEASE_NAME not in names or f"{RELEASE_NAME}/RELEASE.json" not in names:
            raise RuntimeError("Missing release root or manifest")
        # Destination is a fresh private temporary directory. No links or
        # special files are permitted, including on Python 3.10.
        tf.extractall(destination, members=members)
    prefix = destination / RELEASE_NAME
    manifest = json.loads((prefix / "RELEASE.json").read_text())
    inventory = manifest["installed_file_sha256"]
    actual = {p.relative_to(prefix).as_posix() for p in prefix.rglob("*") if p.is_file()}
    if actual != set(inventory) | {"RELEASE.json"} or "RELEASE.json" in inventory:
        raise RuntimeError("Release file inventory mismatch")
    for rel, digest in inventory.items():
        if sha256_file(prefix / rel) != digest:
            raise RuntimeError(f"Release file hash mismatch: {rel}")


def build_mcap_summary_checker(directory: Path) -> Path:
    """Build an independent upstream reader; never load product DSOs to validate their output."""
    checker = directory / "check-mcap-summary"
    run_checked([
        os.environ.get("CXX", "c++"), "-std=c++17", "-O2",
        "-DMCAP_COMPRESSION_NO_LZ4", "-DMCAP_COMPRESSION_NO_ZSTD",
        "-I", str(REPO_ROOT / "third_party/mcap-cpp/cpp/mcap/include"),
        str(REPO_ROOT / "tools/check_mcap_summary.cpp"),
        str(REPO_ROOT / "plugins/storage/mcap/mcap_impl.cpp"),
        "-o", str(checker),
    ])
    return checker


def pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def chmod_tree_ro(root: Path) -> None:
    for dirpath, _, filenames in os.walk(root, topdown=False):
        dp = Path(dirpath)
        for fn in filenames:
            p = dp / fn
            mode = p.stat().st_mode
            p.chmod(0o555 if (mode & 0o111) else 0o444)
        dp.chmod(0o555)


def chmod_tree_rw(root: Path) -> None:
    if not root.exists():
        return
    for dirpath, _, filenames in os.walk(root):
        dp = Path(dirpath)
        dp.chmod(0o755)
        for fn in filenames:
            (dp / fn).chmod(0o644)


def run_checked(cmd: list[str], cwd: Path | None = None, env: dict[str, str] | None = None) -> str:
    res = subprocess.run(cmd, cwd=cwd, env=env, text=True, capture_output=True)
    if res.returncode != 0:
        raise RuntimeError(
            f"Command failed ({res.returncode}): {' '.join(cmd)}\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
    return res.stdout


def http_json(
    base_url: str,
    method: str,
    path: str,
    body: dict | None = None,
    idem_key: str | None = None,
) -> tuple[int, dict, float]:
    headers = {"RoDAQ-API-Version": "3.0"}
    data = None
    if body is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(body).encode("utf-8")
    if idem_key:
        headers["Idempotency-Key"] = idem_key
    req = urllib.request.Request(f"{base_url}{path}", data=data, headers=headers, method=method)
    t0 = time.perf_counter()
    try:
        with urllib.request.urlopen(req, timeout=10) as resp:
            dt_ms = (time.perf_counter() - t0) * 1000.0
            payload = json.loads(resp.read().decode("utf-8"))
            return resp.status, payload, dt_ms
    except urllib.error.HTTPError as e:
        dt_ms = (time.perf_counter() - t0) * 1000.0
        raw = e.read().decode("utf-8", errors="replace")
        return e.code, {"raw": raw}, dt_ms


def http_bytes(base_url: str, path: str, byte_range: str | None = None) -> tuple[int, bytes, dict]:
    headers = {"RoDAQ-API-Version": "3.0"}
    if byte_range:
        headers["Range"] = byte_range
    req = urllib.request.Request(f"{base_url}{path}", headers=headers, method="GET")
    with urllib.request.urlopen(req, timeout=15) as resp:
        return resp.status, resp.read(), dict(resp.headers.items())


def cache_values(directory: Path) -> dict[str, str]:
    values = {}
    for line in (directory / "CMakeCache.txt").read_text(encoding="utf-8").splitlines():
        if line and not line.startswith(("#", "//")) and "=" in line and ":" in line.split("=", 1)[0]:
            key, value = line.split("=", 1)
            values[key.split(":", 1)[0]] = value
    return values


def clean_commit(source: Path) -> str:
    if run_checked(["git", "-C", str(source), "status", "--porcelain",
                    "--untracked-files=no", "--ignore-submodules=none"]).strip():
        raise RuntimeError(f"Dirty tracked sources: {source}")
    return run_checked(["git", "-C", str(source), "rev-parse", "HEAD"]).strip()


def validate_target_host() -> None:
    os_release = dict(line.split("=", 1) for line in Path("/etc/os-release").read_text().splitlines() if "=" in line)
    expected_os = {"humble": "22.04", "jazzy": "24.04"}[ROS_DISTRO]
    if (native_architecture() != ARCH or os_release.get("ID", "").strip('"') != "ubuntu"
            or os_release.get("VERSION_ID", "").strip('"') != expected_os):
        raise RuntimeError("Release host OS/architecture does not match target")
    if os.environ.get("ROS_DISTRO") != ROS_DISTRO:
        raise RuntimeError("Source the matching ROS distribution before verification")


def validate_elf_architecture(binary: Path, arch: str, env: dict[str, str]) -> None:
    elf = run_checked(["readelf", "-h", str(binary)], env=dict(env, LC_ALL="C"))
    machine = re.search(r"^\s*Machine:\s*(.+)$", elf, re.MULTILINE)
    elf_class = re.search(r"^\s*Class:\s*(.+)$", elf, re.MULTILINE)
    if (machine is None or machine.group(1).strip() != ELF_MACHINES[arch]
            or elf_class is None or elf_class.group(1).strip() != "ELF64"):
        raise RuntimeError(f"Incorrect ELF architecture: {binary}")


def prepare_release_build() -> None:
    global WEB_DIST_DIR, WEB_SOURCE_DIR, BUILD_EVIDENCE
    commit = clean_commit(REPO_ROOT)
    validate_target_host()
    cache = cache_values(BUILD_DIR)
    if cache.get("CMAKE_HOME_DIRECTORY") != str(REPO_ROOT) or cache.get("CMAKE_BUILD_TYPE") != "Release":
        raise RuntimeError("Build cache is not a Release build of this source tree")
    if DROGON_SOURCE is None or DROGON_BUILD_DIR is None:
        raise RuntimeError("Prepared Drogon source and build are required")
    drogon_commit = clean_commit(DROGON_SOURCE)
    trantor_commit = clean_commit(DROGON_SOURCE / "trantor")
    if run_checked(["git", "-C", str(DROGON_SOURCE), "describe", "--tags", "--exact-match"]).strip() != "v1.9.14":
        raise RuntimeError("Expected Drogon v1.9.14")
    dc = cache_values(DROGON_BUILD_DIR)
    if dc.get("CMAKE_HOME_DIRECTORY") != str(DROGON_SOURCE) or dc.get("CMAKE_BUILD_TYPE") != "Release":
        raise RuntimeError("Drogon build cache must match its Release source")
    dep_prefix = Path(dc["CMAKE_INSTALL_PREFIX"]).resolve()
    # Reinstall from the explicitly bound dependency build, not an unrelated library prefix.
    run_checked(["cmake", "--build", str(DROGON_BUILD_DIR), "-j", str(BUILD_JOBS)])
    run_checked(["cmake", "--install", str(DROGON_BUILD_DIR)])
    web_root = OUT_DIR / f"web-source-{ROS_DISTRO}"
    web_root.mkdir(parents=True, exist_ok=False)
    archive = subprocess.check_output(["git", "archive", commit, "web"], cwd=REPO_ROOT)
    import io
    with tarfile.open(fileobj=io.BytesIO(archive)) as tf:
        tf.extractall(web_root)
    WEB_SOURCE_DIR = web_root / "web"
    # Rebuild exact locked Web dependencies from the immutable source snapshot.
    run_checked(["npm", "ci", "--offline", "--no-audit", "--no-fund"], cwd=WEB_SOURCE_DIR)
    web_env = dict(os.environ, RODAQ_WEB_BUILD_ID=f"rodaq-web-{commit}")
    run_checked(["npm", "run", "build", "--", "--sourcemap", "hidden"], cwd=WEB_SOURCE_DIR, env=web_env)
    WEB_DIST_DIR = WEB_SOURCE_DIR / "dist"
    web_packages = set()
    for source_map in WEB_DIST_DIR.rglob("*.map"):
        for source in json.loads(source_map.read_text())["sources"]:
            if "node_modules/" in source:
                parts = source.split("node_modules/")[-1].split("/")
                web_packages.add("/".join(parts[:2] if parts[0].startswith("@") else parts[:1]))
        source_map.unlink()
    if not web_packages:
        raise RuntimeError("Web dependency inventory was not generated")
    run_checked(["cmake", "-S", str(REPO_ROOT), "-B", str(BUILD_DIR),
                 f"-DRODAQ_WEB_DIST_DIR={WEB_DIST_DIR}",
                 f"-DDrogon_DIR={dep_prefix / 'lib/cmake/Drogon'}",
                 f"-DTrantor_DIR={dep_prefix / 'lib/cmake/Trantor'}"])
    targets = ["rodaq", "rodaq_ros2_acquisition", "rodaq_mcap_storage"]
    if cache_values(BUILD_DIR).get("RODAQ_BUILD_BEHAVIORAL_FAKES") == "ON":
        targets += ["rodaq_fake_acquisition", "rodaq_fake_storage"]
    run_checked(["cmake", "--build", str(BUILD_DIR), "-j", str(BUILD_JOBS), "--target", *targets])
    cache = cache_values(BUILD_DIR)
    expected_version = re.fullmatch(RELEASE_NAME_PATTERN, RELEASE_NAME).group("version")
    if cache.get("CMAKE_PROJECT_VERSION") != expected_version:
        raise RuntimeError("Configured CMake project version does not match release name")
    link = shlex.split((BUILD_DIR / "server/CMakeFiles/rodaq.dir/link.txt").read_text())
    linked_paths = {(BUILD_DIR / "server" / arg).resolve() for arg in link if arg.endswith(".a")}
    linked_archives = {}
    for name in ("libdrogon.a", "libtrantor.a"):
        path = dep_prefix / "lib" / name
        if path.resolve() not in linked_paths:
            raise RuntimeError(f"Server did not link the prepared dependency: {path}")
        linked_archives[name] = sha256_file(path)
    if clean_commit(REPO_ROOT) != commit or clean_commit(DROGON_SOURCE) != drogon_commit or clean_commit(DROGON_SOURCE / "trantor") != trantor_commit:
        raise RuntimeError("Source identity changed during build")
    json_version = Path(cache["nlohmann_json_DIR"]) / "nlohmann_jsonConfigVersion.cmake"
    version_match = re.search(r'set\(PACKAGE_VERSION "([^"]+)"\)', json_version.read_text())
    if version_match is None:
        raise RuntimeError("Cannot determine selected nlohmann_json version")
    packages = {}
    for name in (f"ros-{ROS_DISTRO}-rclcpp", f"ros-{ROS_DISTRO}-rmw-fastrtps-cpp",
                 f"ros-{ROS_DISTRO}-fastrtps", f"ros-{ROS_DISTRO}-fastcdr",
                 f"ros-{ROS_DISTRO}-rosbag2-storage-mcap"):
        packages[name] = run_checked(["dpkg-query", "-W", "-f=${Version}", name]).strip()
    json_header = Path(cache["nlohmann_json_DIR"]).parents[2] / "include/nlohmann/json.hpp"
    if not json_header.is_file():
        raise RuntimeError("Selected nlohmann_json header cannot be fingerprinted")
    runtime_packages = {}
    for name in ("libjsoncpp25", "libuuid1", "libbrotli1", "zlib1g",
                 "libssl3" if ROS_DISTRO == "humble" else "libssl3t64"):
        runtime_packages[name] = run_checked(["dpkg-query", "-W", "-f=${Version}", name]).strip()
    BUILD_EVIDENCE = {
        "source_commit": commit, "compiler": run_checked([cache["CMAKE_CXX_COMPILER"], "--version"]).splitlines()[0],
        "cmake": run_checked(["cmake", "--version"]).splitlines()[0],
        "node": run_checked(["node", "--version"]).strip(), "npm": run_checked(["npm", "--version"]).strip(),
        "nlohmann_json": version_match.group(1), "nlohmann_json_header_sha256": sha256_file(json_header),
        "ros_packages": packages, "os_runtime_packages": runtime_packages,
        "drogon_commit": drogon_commit, "trantor_commit": trantor_commit,
        "linked_dependency_sha256": linked_archives,
        "web_bundle_packages": {name: json.loads((WEB_SOURCE_DIR / "node_modules" / name / "package.json").read_text())["version"]
                                for name in sorted(web_packages)},
        "web_dist_sha256": {str(p.relative_to(WEB_DIST_DIR)): sha256_file(p)
                            for p in sorted(WEB_DIST_DIR.rglob("*")) if p.is_file()},
    }

    if os.environ.get("GITHUB_ACTIONS") == "true":
        container_image = os.environ.get("RODAQ_CI_IMAGE")
        if not container_image or not container_image.startswith(f"ros:{ROS_DISTRO}-ros-base-") or "@sha256:" not in container_image:
            raise RuntimeError("GitHub Actions Release qualification requires a digest-pinned official ROS ros-base image")
        BUILD_EVIDENCE["build_container_image"] = container_image


def stage_release_package() -> tuple[Path, Path, str]:
    print("[REL-1] Staging final release package...")
    if not (WEB_DIST_DIR / "index.html").exists():
        raise RuntimeError(f"Missing prebuilt web/dist at {WEB_DIST_DIR}")
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    stage_dir = OUT_DIR / "release" / RELEASE_NAME
    if stage_dir.exists():
        raise RuntimeError(f"Refusing to overwrite existing release: {stage_dir}")
    run_checked(["cmake", "--install", str(BUILD_DIR), "--prefix", str(stage_dir), "--strip"])

    # Remove behavioral fake test plugins from production release staging.
    plugins_dir = stage_dir / "lib" / "rodaq" / "plugins"
    for fake in ("rodaq.fake.acquisition", "rodaq.fake.storage"):
        fp = plugins_dir / fake
        if fp.exists():
            chmod_tree_rw(fp)
            shutil.rmtree(fp)

    launcher = (REPO_ROOT / "server/rodaq.sh.in").read_text(encoding="utf-8")
    launcher_path = stage_dir / "rodaq.sh"
    launcher_path.write_text(launcher.replace("@ROS_DISTRO@", ROS_DISTRO), encoding="utf-8")
    launcher_path.chmod(0o755)

    required_files = [
        "rodaq.sh",
        "bin/rodaq",
        "include/rodaq/data/data_service.hpp",
        "lib/librodaq_plugin.so",
        "lib/librodaq_daq.so",
        "lib/librodaq_ros2_support.a",
        "lib/cmake/RoDAQ/RoDAQConfig.cmake",
        "lib/cmake/RoDAQ/RoDAQTargets.cmake",
        "lib/cmake/RoDAQ/RoDAQRos2Targets.cmake",
        "lib/cmake/RoDAQ/RoDAQPlugin.cmake",
        "lib/rodaq/plugins/com.rodaq.acquisition.ros2/1.0.0/manifest.json",
        "lib/rodaq/plugins/com.rodaq.storage.mcap/1.0.0/manifest.json",
        "share/rodaq/api/openapi.yaml",
        "share/rodaq/schemas/task_config.schema.json",
        "share/rodaq/web/index.html",
        "share/rodaq/web/web_manifest.json",
    ]
    for rel in required_files:
        if not (stage_dir / rel).exists():
            raise RuntimeError(f"Missing required release file: {rel}")

    if (stage_dir / "include/rodaq/artifact").exists():
        raise RuntimeError("Obsolete SDK module directory in release package")

    targets_cmake = (stage_dir / "lib/cmake/RoDAQ/RoDAQTargets.cmake").read_text(encoding="utf-8")
    exported = [
        line.strip()
        for line in targets_cmake.splitlines()
        if line.strip().startswith("add_library(rodaq::")
    ]
    expected_exports = [
        "add_library(rodaq::plugin SHARED IMPORTED)",
        "add_library(rodaq::daq SHARED IMPORTED)",
    ]
    if sorted(exported) != sorted(expected_exports):
        raise RuntimeError(f"Unexpected exported CMake targets: {exported}")

    ros2_targets = (stage_dir / "lib/cmake/RoDAQ/RoDAQRos2Targets.cmake").read_text(encoding="utf-8")
    ros2_exported = [line.strip() for line in ros2_targets.splitlines() if line.strip().startswith("add_library(rodaq::")]
    if ros2_exported != ["add_library(rodaq::ros2_support STATIC IMPORTED)"]:
        raise RuntimeError(f"Unexpected ROS 2 component targets: {ros2_exported}")

    # Verify bin/rodaq ELF dynamic tags have zero build-tree RPATH/RUNPATH and zero node dependency.
    readelf_out = run_checked(["readelf", "-d", str(stage_dir / "bin/rodaq")])
    if str(BUILD_DIR) in readelf_out:
        raise RuntimeError(f"Build directory leaked into installed bin/rodaq ELF:\n{readelf_out}")
    if "libnode" in readelf_out.lower():
        raise RuntimeError("Unexpected Node.js shared library dependency in bin/rodaq")

    mcap_dso = stage_dir / "lib/rodaq/plugins/com.rodaq.storage.mcap/1.0.0/lib/librodaq_mcap_storage.so"
    mcap_dynamic = run_checked(["readelf", "-d", str(mcap_dso)])
    forbidden = ("libmcap", "mcap_vendor", "librcl", "librmw", "libament", "liblz4", "libzstd")
    needed = [line.lower() for line in mcap_dynamic.splitlines() if "(NEEDED)" in line]
    if any(name in line for line in needed for name in forbidden):
        raise RuntimeError(f"MCAP plugin unexpectedly depends on ROS or compression libraries: {needed}")
    if not (stage_dir / "share/licenses/RoDAQ/mcap-cpp-LICENSE").is_file():
        raise RuntimeError("Missing standalone MCAP C++ license")

    # Include notices for bundled code; OS/ROS libraries remain target-system dependencies.
    licenses = stage_dir / "share/licenses/RoDAQ"
    licenses.mkdir(parents=True, exist_ok=True)
    if DROGON_SOURCE is None or JSON_LICENSE is None:
        raise RuntimeError("Supply the prepared Drogon source and nlohmann_json license")
    if run_checked(["git", "-C", str(DROGON_SOURCE), "describe", "--tags", "--exact-match"]).strip() != "v1.9.14":
        raise RuntimeError("Drogon license source must match v1.9.14")
    for name, path in {
        "RoDAQ-LICENSE": REPO_ROOT / "LICENSE",
        "fmt-LICENSE": REPO_ROOT / "third_party/fmt/LICENSE",
        "Drogon-LICENSE": DROGON_SOURCE / "LICENSE",
        "Trantor-LICENSE": DROGON_SOURCE / "trantor/License",
        "nlohmann-json-LICENSE": JSON_LICENSE,
        "Vue-LICENSE": WEB_SOURCE_DIR / "node_modules/vue/LICENSE",
    }.items():
        shutil.copy2(path, licenses / name)
    for name, version in BUILD_EVIDENCE["web_bundle_packages"].items():
        root = WEB_SOURCE_DIR / "node_modules" / name
        notices = [p for p in root.iterdir()
                   if p.is_file() and p.name.lower().startswith(("license", "copying", "notice"))]
        if not notices:
            raise RuntimeError(f"No license notice in bundled Web package {name}@{version}")
        for notice in notices:
            shutil.copy2(notice, licenses / f"web-{name.replace('/', '-')}-{version}-{notice.name}")

    # Runtime checks must not inherit arbitrary development prefixes.
    env = os.environ.copy()
    ros_paths = [p for p in env.get("LD_LIBRARY_PATH", "").split(":")
                 if p.startswith(f"/opt/ros/{ROS_DISTRO}/")]
    env["LD_LIBRARY_PATH"] = ":".join([str(stage_dir / "lib"), *ros_paths])
    dependency_reports = {}
    for binary in [stage_dir / "bin/rodaq", *sorted((stage_dir / "lib").glob("librodaq*.so")),
                   *sorted(plugins_dir.glob("*/*/lib/*.so"))]:
        validate_elf_architecture(binary, ARCH, env)
        dynamic = run_checked(["readelf", "-d", str(binary)])
        if any("RPATH" in l or "RUNPATH" in l for l in dynamic.splitlines()):
            raise RuntimeError(f"Unexpected installed RPATH/RUNPATH: {binary}")
        deps = run_checked(["ldd", str(binary)], env=env)
        if "not found" in deps:
            raise RuntimeError(f"Unresolved dependency: {binary}\n{deps}")
        for path in re.findall(r"=> (/[^ ]+)", deps):
            if not any(path.startswith(prefix) for prefix in (str(stage_dir) + "/", "/lib/", "/lib64/", "/usr/lib/", f"/opt/ros/{ROS_DISTRO}/")):
                raise RuntimeError(f"Unexpected development dependency: {path}")
        dependency_reports[str(binary.relative_to(stage_dir))] = re.sub(r" \(0x[0-9a-f]+\)", "", deps.replace(str(stage_dir), "<PACKAGE>"))
    (stage_dir / "DEPENDENCIES.txt").write_text(
        "\n".join(f"[{name}]\n{deps}" for name, deps in dependency_reports.items()),
        encoding="utf-8")
    shutil.copy2(REPO_ROOT / "server/README.md", stage_dir / "README.md")
    commit = clean_commit(REPO_ROOT)
    if commit != BUILD_EVIDENCE["source_commit"]:
        raise RuntimeError("Source changed before packaging")
    release = {
        "release_name": RELEASE_NAME,
        **BUILD_EVIDENCE,
        "source_commit": commit,
        "ros_distro": ROS_DISTRO,
        "architecture": ARCH,
        "build_type": "Release",
        "drogon_commit": run_checked(["git", "-C", str(DROGON_SOURCE), "rev-parse", "HEAD"]).strip(),
        "trantor_commit": run_checked(["git", "-C", str(DROGON_SOURCE / "trantor"), "rev-parse", "HEAD"]).strip(),
        "submodules": run_checked(["git", "-C", str(REPO_ROOT), "submodule", "status"]).splitlines(),
        "web_lock_sha256": sha256_file(REPO_ROOT / "web/package-lock.json"),
        "os_release": Path("/etc/os-release").read_text(encoding="utf-8"),
        "installed_file_sha256": {str(p.relative_to(stage_dir)): sha256_file(p)
                                   for p in sorted(stage_dir.rglob("*")) if p.is_file()},
        "qualification": f"{ARCH} release candidate; production qualification separate",
    }
    (stage_dir / "RELEASE.json").write_text(json.dumps(release, indent=2) + "\n", encoding="utf-8")
    tarball = OUT_DIR / f"{RELEASE_NAME}.tar.gz"
    temporary_tar = tarball.with_suffix(".tmp")
    with tarfile.open(temporary_tar, "w:gz") as tf:
        tf.add(stage_dir, arcname=RELEASE_NAME)
    temporary_tar.replace(tarball)
    digest = sha256_file(tarball)
    print(f"  Staged tarball: {tarball} ({tarball.stat().st_size} bytes, sha256={digest[:16]}...)")
    return stage_dir, tarball, digest


def replay_out_of_tree_sdk(tarball: Path) -> dict:
    print("[REL-2] Running out-of-tree C11/C++17 SDK & isolated official plugin replay from relocated release tarball...")
    tmp = Path(tempfile.mkdtemp(prefix="rodaq-rel-oot-"))
    try:
        extract_release(tarball, tmp)
        relocated_prefix = tmp / RELEASE_NAME

        src = tmp / "oot_project"
        src.mkdir()
        (src / "CMakeLists.txt").write_text(
            """cmake_minimum_required(VERSION 3.22)
project(RoDAQOutOfTreeReplay LANGUAGES C CXX)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(RoDAQ REQUIRED CONFIG)

add_library(oot_c_plugin SHARED c_plugin.c)
target_link_libraries(oot_c_plugin PRIVATE rodaq::plugin)
rodaq_register_plugin(oot_c_plugin
    PLUGIN_ID "com.example.rel.c_probe"
    PLUGIN_NAME "Release OOT C Probe"
    PLUGIN_VERSION "1.0.0")

add_library(oot_cpp_plugin SHARED cpp_plugin.cpp)
target_link_libraries(oot_cpp_plugin PRIVATE rodaq::plugin)
rodaq_register_plugin(oot_cpp_plugin
    PLUGIN_ID "com.example.rel.cpp_probe"
    PLUGIN_NAME "Release OOT C++ Probe"
    PLUGIN_VERSION "1.0.0")

add_executable(oot_consumer consumer.cpp)
target_link_libraries(oot_consumer PRIVATE rodaq::daq rodaq::plugin)
""",
            encoding="utf-8",
        )

        (src / "c_plugin.c").write_text(
            """#include <rodaq/c/plugin.h>
#include <stddef.h>

static rodaq_status_code_t c_configure(
    rodaq_plugin_context_t* context,
    const rodaq_application_callbacks_t* application,
    const rodaq_config_t* config,
    rodaq_error_t* error) {
    (void)context;
    (void)application;
    (void)config;
    (void)error;
    return RODAQ_STATUS_OK;
}

static rodaq_status_code_t c_query(
    rodaq_plugin_context_t* context,
    const rodaq_interface_query_t* query,
    rodaq_interface_reference_t* out,
    rodaq_error_t* error) {
    (void)context;
    (void)query;
    (void)error;
    if (out != NULL) {
        out->context = NULL;
        out->vtable = NULL;
        out->vtable_size = 0;
        out->negotiated_version.major = 0;
        out->negotiated_version.minor = 0;
    }
    return RODAQ_STATUS_NOT_FOUND;
}

static rodaq_status_code_t c_shutdown(
    rodaq_plugin_context_t* context, rodaq_deadline_t deadline, rodaq_error_t* error) {
    (void)context;
    (void)deadline;
    (void)error;
    return RODAQ_STATUS_OK;
}

static void c_destroy(rodaq_plugin_context_t* context) { (void)context; }

static const rodaq_plugin_instance_vtable_t kVtable = {
    {sizeof(rodaq_plugin_instance_vtable_t)},
    c_configure,
    c_query,
    c_shutdown,
    c_destroy,
};

rodaq_status_code_t rodaq_plugin_create_instance(
    rodaq_plugin_instance_t* instance, rodaq_error_t* error) {
    (void)error;
    static int marker = 1;
    if (instance == NULL) {
        return RODAQ_STATUS_INVALID_ARGUMENT;
    }
    instance->context = (rodaq_plugin_context_t*)&marker;
    instance->vtable = &kVtable;
    return RODAQ_STATUS_OK;
}
""",
            encoding="utf-8",
        )

        (src / "cpp_plugin.cpp").write_text(
            """#include <rodaq/plugin/authoring.hpp>

class RelCppProbe : public rodaq::plugin::PluginBase {
public:
    rodaq::Result<void> configure(rodaq::plugin::PluginSetup&) override { return {}; }
    rodaq::Result<void> shutdown(rodaq::plugin::Deadline) override { return {}; }
};

RODAQ_DEFINE_PLUGIN(RelCppProbe)
""",
            encoding="utf-8",
        )

        (src / "consumer.cpp").write_text(
            """#include <rodaq/daq/runtime.hpp>
#include <rodaq/plugin/close_future.hpp>
#include <rodaq/plugin/instance.hpp>
#include <rodaq/plugin/library.hpp>
#include <rodaq/plugin/manager.hpp>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "missing plugin search dir\\n";
        return 2;
    }
    rodaq::plugin::PluginManagerOptions opts;
    opts.search_paths = {std::filesystem::path(argv[1])};
    opts.max_loaded_plugins = 4;
    opts.max_instances = 4;
    opts.max_config_size = 4096;
    opts.shutdown_timeout = std::chrono::seconds(5);
    auto mgr = rodaq::plugin::PluginManager::create(std::move(opts));
    if (!mgr.ok()) {
        std::cerr << "PluginManager::create failed: " << mgr.status().message() << "\\n";
        return 3;
    }
    auto dl = rodaq::plugin::Deadline::after(std::chrono::seconds(5));
    if (!dl.ok()) {
        return 3;
    }
    for (const char* id : {"com.example.rel.c_probe", "com.example.rel.cpp_probe"}) {
        auto lib = mgr.value().load(id, "1.0.0");
        if (!lib.ok()) {
            std::cerr << "load failed for " << id << ": " << lib.status().message() << "\\n";
            return 4;
        }
        auto inst = lib.value().create_instance("");
        if (!inst.ok()) {
            std::cerr << "create_instance failed for " << id << ": " << inst.status().message() << "\\n";
            return 5;
        }
        auto closed = inst.value().close(dl.value());
        if (!closed.ok()) {
            std::cerr << "close failed for " << id << "\\n";
            return 6;
        }
    }
    auto sh = mgr.value().shutdown(dl.value());
    if (!sh.ok()) {
        std::cerr << "manager shutdown failed\\n";
        return 7;
    }
    // Verify public rodaq::daq symbol linkage as well.
    auto bad_open = rodaq::DaqRuntime::open(rodaq::DaqOpenOptions{});
    if (bad_open.ok()) {
        return 8;
    }
    std::cout << "OOT_REPLAY_OK\\n";
    return 0;
}
""",
            encoding="utf-8",
        )

        bld = tmp / "oot_build"
        oot_install = tmp / "oot_install"
        run_checked(
            [
                "bash",
                "-lc",
                f'source /opt/ros/{ROS_DISTRO}/setup.bash && '
                f'cmake -S "{src}" -B "{bld}" -DCMAKE_PREFIX_PATH="{relocated_prefix}" && '
                f'cmake --build "{bld}" -j{BUILD_JOBS} && '
                f'cmake --install "{bld}" --prefix "{oot_install}"',
            ]
        )

        oot_plugins = oot_install / "lib" / "rodaq" / "plugins"
        chmod_tree_ro(oot_plugins)

        env = os.environ.copy()
        env["LD_LIBRARY_PATH"] = f"{relocated_prefix / 'lib'}:{env.get('LD_LIBRARY_PATH', '')}"
        out = run_checked([str(bld / "oot_consumer"), str(oot_plugins)], env=env)
        if "OOT_REPLAY_OK" not in out:
            raise RuntimeError(f"Unexpected consumer output: {out}")

        # Verify official MCAP & ROS 2 plugins build completely standalone from isolated copies
        # against the relocated release tarball prefix (zero repo parent directory access).
        iso_mcap_src = tmp / "isolated_mcap"
        iso_ros2_src = tmp / "isolated_ros2"
        shutil.copytree(REPO_ROOT / "plugins/storage/mcap", iso_mcap_src)
        shutil.copytree(REPO_ROOT / "plugins/acquisition/ros2", iso_ros2_src)
        for isolated_src in (iso_mcap_src, iso_ros2_src):
            for support_file in (
                "internal/strict_json.hpp",
                "cmake/RoDAQQuality.cmake",
                "cmake/RoDAQWarnings.cmake",
                ".clang-tidy",
            ):
                shutil.copy2(REPO_ROOT / support_file, isolated_src)
        mcap_include = REPO_ROOT / "third_party/mcap-cpp/cpp/mcap/include"

        run_checked(
            [
                "bash",
                "-lc",
                f'source /opt/ros/{ROS_DISTRO}/setup.bash && '
                f'cmake -S "{iso_mcap_src}" -B "{tmp / "iso_mcap_build"}" -DCMAKE_PREFIX_PATH="{relocated_prefix}" '
                f'-DRODAQ_MCAP_CPP_INCLUDE_DIR="{mcap_include}" -DRODAQ_WARNINGS_AS_ERRORS=ON && '
                f'cmake --build "{tmp / "iso_mcap_build"}" -j{BUILD_JOBS} && '
                f'cmake -S "{iso_ros2_src}" -B "{tmp / "iso_ros2_build"}" -DCMAKE_PREFIX_PATH="{relocated_prefix}" '
                '-DRODAQ_WARNINGS_AS_ERRORS=ON && '
                f'cmake --build "{tmp / "iso_ros2_build"}" -j{BUILD_JOBS}',
            ]
        )

        print("  Out-of-tree C11/C++17 SDK & isolated official MCAP/ROS2 plugin replay PASSED.")
        return {
            "status": "passed",
            "c_plugin": "com.example.rel.c_probe@1.0.0",
            "cpp_plugin": "com.example.rel.cpp_probe@1.0.0",
            "isolated_official_mcap_build": True,
            "isolated_official_ros2_build": True,
            "relocated_prefix_tested": True,
        }
    finally:
        chmod_tree_rw(tmp)
        shutil.rmtree(tmp, ignore_errors=True)


def run_installed_ros2_mcap_workload_and_restart_check(tarball: Path) -> dict:
    print("[REL-3] Running relocated release ROS 2 -> MCAP workload, ros2 bag info & SIGKILL restart check...")
    tmp = Path(tempfile.mkdtemp(prefix="rodaq-rel-runtime-"))
    daemon: subprocess.Popen | None = None
    ros_pub: subprocess.Popen | None = None
    try:
        extract_release(tarball, tmp)
        prefix = tmp / RELEASE_NAME
        release = json.loads((prefix / "RELEASE.json").read_text())
        assert release["release_name"] == RELEASE_NAME
        assert release["ros_distro"] == ROS_DISTRO and release["architecture"] == ARCH
        validate_elf_architecture(prefix / "bin/rodaq", ARCH, os.environ.copy())
        plugins = prefix / "lib/rodaq/plugins"
        summary_checker = build_mcap_summary_checker(tmp)
        summary_checks = []

        state_dir = tmp / "state"
        vol_dir = tmp / "volume"
        state_dir.mkdir()
        vol_dir.mkdir()

        port = pick_free_port()
        base_url = f"http://127.0.0.1:{port}"
        dep_file = tmp / "deployment.json"

        def write_dep(mode: str) -> None:
            dep_file.write_text(
                json.dumps(
                    {
                        "format_version": "2.0",
                        "static_assets_root": str(prefix / "share/rodaq/web"),
                        "server": {
                            "format_version": "1.0",
                            "http": {"listen_address": "127.0.0.1", "port": port, "worker_threads": 2},
                        },
                        "daq": {
                            "state_root": str(state_dir),
                            "volume_root": str(vol_dir),
                            "mode": mode,
                            "plugin_search_paths": [str(plugins)],
                            "qualified_runtime_profile_id": f"rel-devhost-{ROS_DISTRO}-mcap",
                            "max_tasks": 2,
                            "max_pipelines_per_task": 2,
                            "volume": {
                                "name": "local",
                                "durability_profile": "normal",
                            },
                            "profiles": [
                                {
                                    "name": "default",
                                    "payload_pool_bytes": 2097152,
                                    "max_payload_bytes": 65536,
                                    "max_logical_bytes": 2097152,
                                    "max_segment_physical_bytes": 16777216,
                                    "max_descriptors": 32,
                                    "max_prepared_descriptors": 32,
                                    "max_streams": 8,
                                }
                            ],
                            "allowed_backends": [
                                {
                                    "plugin_id": "com.rodaq.acquisition.ros2",
                                    "plugin_version": "1.0.0",
                                    "role": "acquisition",
                                    "support_status": "required",
                                    "qualification_status": "qualified",
                                },
                                {
                                    "plugin_id": "com.rodaq.storage.mcap",
                                    "plugin_version": "1.0.0",
                                    "role": "storage",
                                    "storage_format": "mcap",
                                    "support_status": "required",
                                    "qualification_status": "qualified",
                                },
                            ],
                        },
                    },
                    indent=2,
                ),
                encoding="utf-8",
            )

        def start_daemon(mode: str) -> subprocess.Popen:
            write_dep(mode)
            cmd = (
                f'source /opt/ros/{ROS_DISTRO}/setup.bash && '
                f'export LD_LIBRARY_PATH="{prefix / "lib"}:$LD_LIBRARY_PATH" && '
                f'exec "{prefix / "bin/rodaq"}" --config "{dep_file}"'
            )
            p = subprocess.Popen(
                ["bash", "-lc", cmd],
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
            )
            deadline = time.monotonic() + 15.0
            while time.monotonic() < deadline:
                try:
                    code, data, _ = http_json(base_url, "GET", "/api/system")
                    if code == 200 and data.get("data", {}).get("server_phase") == "ready":
                        return p
                except Exception:
                    pass
                if p.poll() is not None:
                    out = p.stdout.read() if p.stdout else ""
                    raise RuntimeError(f"rodaq exited early ({p.returncode}):\n{out}")
                time.sleep(0.05)
            p.terminate()
            try:
                out, _ = p.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                p.kill()
                out, _ = p.communicate()
            raise RuntimeError(f"rodaq did not reach ready phase:\n{out}")

        # Multi-topic ROS 2 publisher: /rel_chatter (60 KB @ 50 Hz) + /rel_telemetry (100 Hz).
        pub_py = tmp / "rel_pub.py"
        pub_py.write_text(
            """import rclpy, time
from rclpy.node import Node
from std_msgs.msg import String
rclpy.init()
node = Node('rodaq_rel_qual_pub')
p1 = node.create_publisher(String, '/rel_chatter', 50)
p2 = node.create_publisher(String, '/rel_telemetry', 50)
big_pad = 'B' * 60000
small_pad = 'T' * 512
i = 0
try:
    while rclpy.ok():
        p2.publish(String(data=f'rel-telemetry-{i}-{small_pad}'))
        if i % 2 == 0:
            p1.publish(String(data=f'rel-chatter-{i}-{big_pad}'))
        i += 1
        time.sleep(0.01)
except KeyboardInterrupt:
    pass
finally:
    node.destroy_node()
    rclpy.shutdown()
""",
            encoding="utf-8",
        )
        if not EXTERNAL_PUBLISHER:
            ros_pub = subprocess.Popen(
                ["bash", "-lc", f'source /opt/ros/{ROS_DISTRO}/setup.bash && export ROS_DOMAIN_ID={ROS_DOMAIN_ID} && exec python3 "{pub_py}"'],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            )

        daemon = start_daemon("initialize")

        # Verify static web root & manifest served by relocated installed binary.
        st_html, html_bytes, _ = http_bytes(base_url, "/")
        assert st_html == 200 and b"<div id=\"app\">" in html_bytes

        # Create multi-stream ROS 2 -> MCAP Task under frozen simplified TaskConfig.
        task_cfg = {
            "format_version": "2.0",
            "name": f"rel-{ROS_DISTRO}-mcap-qual",
            "pipelines": [
                {
                    "segment_policy": {
                        "mode": "auto_rotation",
                        "max_duration_ms": 2000,
                        "max_physical_bytes": None,
                    },
                    "retention_policy": {
                        "mode": "keep_all",
                        "max_duration_ms": None,
                        "max_physical_bytes": None,
                    },
                    "required": True,
                    "resource_profile": "default",
                    "output_root": "local",
                    "acquisition": {
                        "plugin_id": "com.rodaq.acquisition.ros2",
                        "plugin_version": "1.0.0",
                        "config": {
                            "format_version": "2.0",
                            "domain_id": ROS_DOMAIN_ID,
                            "executor_threads": 2,
                            "graph_poll_interval": {"value": "200", "unit": "ms"},
                            "streams": [
                                {"stream_key": "chatter", "topic": "/rel_chatter", "qos": {"mode": "adapt", "depth": "50"}},
                                {"stream_key": "telemetry", "topic": "/rel_telemetry", "qos": {"mode": "adapt", "depth": "50"}},
                            ],
                        },
                    },
                    "storage": {
                        "plugin_id": "com.rodaq.storage.mcap",
                        "plugin_version": "1.0.0",
                        "config": {
                            "format_version": "1.0",
                            "profile": "ros2",
                            "compression": "none",
                            "chunk_mode": "none",
                            "chunk_crc": False,
                            "message_index": False,
                            "summary": True,
                        },
                    },
                    "streams": [
                        {"stream_key": "chatter", "name": "chatter", "readiness_policy": "entry_ready"},
                        {"stream_key": "telemetry", "name": "telemetry", "readiness_policy": "entry_ready"},
                    ],
                }
            ],
        }
        code, created, _ = http_json(base_url, "POST", "/api/tasks", task_cfg, idem_key="rel-create-1")
        assert code == 201, f"create failed: {code} {created}"
        task_id = created["data"]["task_id"]

        def wait_op(op_id: str, owner: str = task_id) -> dict:
            dl = time.monotonic() + 15.0
            while time.monotonic() < dl:
                c, body, _ = http_json(base_url, "GET", f"/api/tasks/{owner}/operations/{op_id}")
                if c == 200 and body["data"]["state"] in ("succeeded", "failed", "partially_succeeded", "superseded"):
                    return body["data"]
                time.sleep(0.05)
            raise RuntimeError(f"Operation {op_id} timed out")

        code, op, _ = http_json(
            base_url,
            "POST",
            f"/api/tasks/{task_id}/operations",
            {"kind": "start", "parameters": {}},
            idem_key="rel-start-1",
        )
        assert code == 202, f"start rejected: {code} {op}"
        st = wait_op(op["data"]["operation_id"])
        assert st["state"] == "succeeded", f"start failed: {st}"

        rolling_task_id = None
        rolling_seen = set()
        rolling_result = None
        if not EXTERNAL_PUBLISHER:
            rolling_config = json.loads(json.dumps(task_cfg))
            rolling_config["name"] = "rel-rolling-secondary"
            rolling_config["pipelines"][0]["segment_policy"]["max_duration_ms"] = 1000
            rolling_config["pipelines"][0]["retention_policy"] = {"mode": "rolling", "max_duration_ms": None,
                                                  "max_physical_bytes": 4194304}
            c, created2, _ = http_json(base_url, "POST", "/api/tasks", rolling_config, idem_key="rel-create-2")
            assert c == 201, created2
            rolling_task_id = created2["data"]["task_id"]
            c, op2, _ = http_json(base_url, "POST", f"/api/tasks/{rolling_task_id}/operations",
                                  {"kind": "start", "parameters": {}}, idem_key="rel-start-2")
            assert c == 202 and wait_op(op2["data"]["operation_id"], rolling_task_id)["state"] == "succeeded"

        # Sample system & runtime for ~4.5s (triggers >=2 rotated single-file MCAP segments).
        api_latencies_ms: list[float] = []
        rss_samples: list[int] = []
        fd_samples: list[int] = []
        thread_samples: list[int] = []
        queue_rec_hwm = 0
        queue_bytes_hwm = 0
        max_accepted_records = 0
        t_rec_start = time.monotonic()
        for _ in range(45):
            c1, sys_body, dt1 = http_json(base_url, "GET", "/api/system")
            c2, rt_body, dt2 = http_json(base_url, "GET", f"/api/tasks/{task_id}/runtime")
            assert c1 == 200 and c2 == 200
            api_latencies_ms.extend([dt1, dt2])
            res = sys_body["data"]["resources"]
            rss_samples.append(int(res["rss_bytes"]))
            fd_samples.append(int(res["open_fds"]))
            thread_samples.append(int(res["threads"]))
            for p in rt_body["data"]["pipelines"]:
                max_accepted_records = max(max_accepted_records, int(p["admission"]["accepted_records"]))
                queue_rec_hwm = max(queue_rec_hwm, int(p["queue"]["high_watermark_records"]))
                queue_bytes_hwm = max(queue_bytes_hwm, int(p["queue"]["high_watermark_bytes"]))
            if rolling_task_id:
                c, rolling_page, _ = http_json(base_url, "GET", f"/api/data?task_id={rolling_task_id}&limit=50")
                assert c == 200 and not rolling_page["data"]["has_more"]
                rolling_seen.update(item["data_id"] for item in rolling_page["data"]["items"])
            time.sleep(0.1)
        rec_elapsed_s = max(0.1, time.monotonic() - t_rec_start)
        if rolling_task_id:
            c, stop2, _ = http_json(base_url, "POST", f"/api/tasks/{rolling_task_id}/operations",
                                    {"kind": "stop", "parameters": {}}, idem_key="rel-stop-2")
            assert c == 202 and wait_op(stop2["data"]["operation_id"], rolling_task_id)["state"] == "succeeded"
            c, primary, _ = http_json(base_url, "GET", f"/api/tasks/{task_id}")
            assert c == 200 and primary["data"]["desired_state"] == "running"
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                c, page, _ = http_json(base_url, "GET", f"/api/data?task_id={rolling_task_id}&limit=50")
                assert c == 200 and not page["data"]["has_more"]
                items = page["data"]["items"]
                current = {item["data_id"] for item in items}
                rolling_seen.update(current)
                size = sum(int(item["physical_bytes"]) for item in items)
                if current and rolling_seen - current and size <= 4194304:
                    rolling_result = {"observed": len(rolling_seen), "retained": len(current),
                                      "reclaimed": len(rolling_seen - current), "retained_bytes": size}
                    break
                time.sleep(0.1)
            assert rolling_result is not None, "Rolling retention did not settle within the bounded probe"


        # Pause -> Resume -> Stop lifecycle check.
        for kind in ("pause", "resume", "stop"):
            if kind == "stop":
                time.sleep(0.5)
            c, op_b, _ = http_json(
                base_url,
                "POST",
                f"/api/tasks/{task_id}/operations",
                {"kind": kind, "parameters": {}},
                idem_key=f"rel-{kind}-1",
            )
            assert c == 202, f"{kind} rejected: {c} {op_b}"
            res_op = wait_op(op_b["data"]["operation_id"])
            assert res_op["state"] == "succeeded", f"{kind} failed: {res_op}"

        # Query committed MCAP data & verify >=2 segments committed.
        c, data_body, _ = http_json(base_url, "GET", f"/api/data?task_id={task_id}&limit=50")
        assert c == 200
        data_items = data_body["data"]["items"]
        assert len(data_items) >= 2, f"Expected >=2 rotated MCAP data, got {len(data_items)}"
        total_committed_bytes = sum(int(a["physical_bytes"]) for a in data_items)

        first_data_id = data_items[0]["data_id"]
        c, detail_body, _ = http_json(base_url, "GET", f"/api/data/{first_data_id}")
        assert c == 200
        mcap_file = next(f for f in detail_body["data"]["files"] if f["display_name"].endswith(".mcap"))

        # Full download + Range 206 download check.
        sc_full, full_bytes, _ = http_bytes(base_url, mcap_file["download_url"])
        assert sc_full == 200 and len(full_bytes) == int(mcap_file["size"])
        sc_range, range_bytes, _ = http_bytes(base_url, mcap_file["download_url"], byte_range="bytes=0-15")
        assert sc_range == 206 and range_bytes == full_bytes[:16]

        # Independent ROS 2 `ros2 bag info` verification on downloaded single-file MCAP.
        dl_mcap = tmp / "downloaded_rel.mcap"
        dl_mcap.write_bytes(full_bytes)
        summary_checks.append(json.loads(run_checked([str(summary_checker), str(dl_mcap)])))
        bag_info = run_checked(
            ["bash", "-lc", f'source /opt/ros/{ROS_DISTRO}/setup.bash && ros2 bag info -s mcap "{dl_mcap}"']
        )
        assert "/rel_chatter" in bag_info and "/rel_telemetry" in bag_info, f"Missing topics in ros2 bag info:\n{bag_info}"

        def committed_snapshot(expected_ids=None) -> dict:
            c, page, _ = http_json(base_url, "GET", "/api/data?limit=50")
            assert c == 200 and not page["data"]["has_more"], page
            snapshot = {}
            for item in page["data"]["items"]:
                data_id = item["data_id"]
                if expected_ids is not None and data_id not in expected_ids:
                    continue
                c, detail, _ = http_json(base_url, "GET", f"/api/data/{data_id}")
                assert c == 200
                assert detail["data"]["coverage"]["complete"], detail
                files = {}
                for file in detail["data"]["files"]:
                    req = urllib.request.Request(
                        base_url + file["download_url"],
                        headers={"RoDAQ-API-Version": "3.0"})
                    digest = hashlib.sha256()
                    size = 0
                    candidate = tmp / "summary-candidate.mcap"
                    with urllib.request.urlopen(req, timeout=15) as response, candidate.open("wb") as copy:
                        assert response.status == 200
                        for chunk in iter(lambda: response.read(65536), b""):
                            size += len(chunk)
                            digest.update(chunk)
                            copy.write(chunk)
                    assert size == int(file["size"])
                    if file["display_name"].endswith(".mcap"):
                        summary_checks.append(json.loads(run_checked([str(summary_checker), str(candidate)])))
                    files[file["file_id"]] = {"size": size, "sha256": digest.hexdigest()}
                assert files and data_id not in snapshot
                snapshot[data_id] = files
            return snapshot

        before_restart = committed_snapshot()
        assert {x["data_id"] for x in data_items} <= set(before_restart)
        if EXPORT_MCAP is not None:
            shutil.copy2(dl_mcap, EXPORT_MCAP)

        # SIGKILL during active recording -> restart rebuilds Catalog synchronously,
        # cleans staging .tmp, preserves committed data byte-for-byte, and starts Task in Stopped.
        c, op_s1, _ = http_json(
            base_url,
            "POST",
            f"/api/tasks/{task_id}/operations",
            {"kind": "start", "parameters": {}},
            idem_key="rel-start-before-kill",
        )
        assert c == 202
        assert wait_op(op_s1["data"]["operation_id"])["state"] == "succeeded"
        time.sleep(0.6)

        daemon.kill()
        daemon.wait(timeout=5)
        daemon = None

        t_restart0 = time.perf_counter()
        daemon = start_daemon("existing")
        restart_ready_ms = round((time.perf_counter() - t_restart0) * 1000.0, 1)

        c, data_after, _ = http_json(base_url, "GET", f"/api/data?task_id={task_id}&limit=50")
        assert c == 200
        after_restart = committed_snapshot(set(before_restart))
        missing = set(before_restart) - set(after_restart)
        changed = [data_id for data_id, files in before_restart.items()
                   if data_id in after_restart and after_restart[data_id] != files]
        assert not missing and not changed, (missing, changed)
        sc_after, after_bytes, _ = http_bytes(base_url, mcap_file["download_url"])
        assert sc_after == 200 and after_bytes == full_bytes

        # Under frozen simplified contract, Tasks restart cleanly in Stopped (ready for immediate Start).
        c_t, task_after, _ = http_json(base_url, "GET", f"/api/tasks/{task_id}")
        assert c_t == 200, f"GET task after restart failed: {c_t} {task_after}"
        assert task_after["data"]["desired_state"] == "stopped", f"Unexpected post-restart task: {task_after}"
        assert task_after["data"]["execution_condition"] == "idle", f"Unexpected post-restart task: {task_after}"

        c, op_r, _ = http_json(
            base_url,
            "POST",
            f"/api/tasks/{task_id}/operations",
            {"kind": "start", "parameters": {}},
            idem_key="rel-start-after-restart",
        )
        assert c == 202, f"post-restart start failed: {c} {op_r}"
        assert wait_op(op_r["data"]["operation_id"])["state"] == "succeeded"
        time.sleep(0.4)

        c, op_st, _ = http_json(
            base_url,
            "POST",
            f"/api/tasks/{task_id}/operations",
            {"kind": "stop", "parameters": {}},
            idem_key="rel-stop-after-restart",
        )
        assert c == 202
        assert wait_op(op_st["data"]["operation_id"])["state"] == "succeeded"

        # Mid-download HTTP client disconnect releases ReadLease so subsequent Reset succeeds cleanly.
        raw_sock = socket.create_connection(("127.0.0.1", port), timeout=5)
        raw_req = (
            f"GET {mcap_file['download_url']} HTTP/1.1\r\n"
            f"Host: 127.0.0.1:{port}\r\n"
            f"RoDAQ-API-Version: 3.0\r\n"
            f"Connection: close\r\n\r\n"
        ).encode("ascii")
        raw_sock.sendall(raw_req)
        _ = raw_sock.recv(128)
        raw_sock.close()

        dl_clean = time.monotonic() + 5.0
        while time.monotonic() < dl_clean:
            _, sb, _ = http_json(base_url, "GET", "/api/system")
            if int(sb["data"]["backlog"]["active_downloads"]) == 0:
                break
            time.sleep(0.05)
        _, sb_final, _ = http_json(base_url, "GET", "/api/system")
        assert int(sb_final["data"]["backlog"]["active_downloads"]) == 0

        c, op_reset, _ = http_json(
            base_url,
            "POST",
            f"/api/tasks/{task_id}/operations",
            {"kind": "reset", "parameters": {}},
            idem_key="rel-reset-final",
        )
        assert c == 202
        reset_res = wait_op(op_reset["data"]["operation_id"])
        assert reset_res["state"] == "succeeded", f"Reset after download disconnect failed: {reset_res}"

        # Clean SIGTERM shutdown -> exit code 0.
        daemon.send_signal(signal.SIGTERM)
        rc = daemon.wait(timeout=10)
        assert rc == 0, f"Expected exit code 0 on SIGTERM, got {rc}"
        daemon = None

        # Exercise the actual no-config launcher and default data root. Reuse the
        # existing publisher and TaskConfig; verify a committed recording after
        # moving the installed application, without touching its writable roots.
        local_home = tmp / "local-home"
        local_home.mkdir()
        local_root = local_home / ".local/share/rodaq"
        base_url = f"http://127.0.0.1:{pick_free_port()}"
        local_port = base_url.rsplit(":", 1)[1]
        local_env = dict(os.environ, HOME=str(local_home))
        local_snapshot = {}
        local_task_id = None
        for launch in range(2):
            if launch:
                relocated = tmp / "relocated application"
                prefix.rename(relocated)
                prefix = relocated
            daemon = subprocess.Popen(
                [str(prefix / "rodaq.sh"), "--port", local_port],
                cwd=tmp, env=local_env,
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
            )
            deadline = time.monotonic() + 15.0
            while time.monotonic() < deadline:
                if daemon.poll() is not None:
                    raise RuntimeError(f"Default launcher exited: {daemon.stdout.read()}")
                try:
                    code, data, _ = http_json(base_url, "GET", "/api/system")
                    if code == 200 and data.get("data", {}).get("server_phase") == "ready":
                        break
                except (OSError, ValueError):
                    pass
                time.sleep(0.1)
            else:
                raise RuntimeError("Default launcher did not become ready")
            assert http_bytes(base_url, "/")[0] == 200
            assert local_root.is_dir()
            if launch == 0:
                duplicate = subprocess.run(
                    [str(prefix / "rodaq.sh"), "--port", str(pick_free_port())],
                    cwd=tmp, env=local_env, stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT, text=True, timeout=10,
                )
                assert duplicate.returncode != 0, duplicate.stdout
                assert "already locked by another instance" in duplicate.stdout, duplicate.stdout
                assert http_json(base_url, "GET", "/api/system")[0] == 200
                # Portable TaskConfig admission does not interpret private plugin fields.
                # The plugin must reject invalid configuration before recording opens,
                # and its bounded diagnostic must survive the Operation projection.
                invalid_config = json.loads(json.dumps(task_cfg))
                invalid_config["name"] = "rel-invalid-ros-domain"
                invalid_config["pipelines"][0]["acquisition"]["config"]["domain_id"] = 233
                code, invalid_created, _ = http_json(
                    base_url, "POST", "/api/tasks", invalid_config, idem_key="local-invalid-create")
                assert code == 201, invalid_created
                invalid_task_id = invalid_created["data"]["task_id"]
                code, invalid_start, _ = http_json(
                    base_url, "POST", f"/api/tasks/{invalid_task_id}/operations",
                    {"kind": "start", "parameters": {}}, idem_key="local-invalid-start")
                assert code == 202, invalid_start
                invalid_result = wait_op(invalid_start["data"]["operation_id"], invalid_task_id)
                assert invalid_result["state"] == "failed", invalid_result
                assert invalid_result["failure_domain"] == "pipeline", invalid_result
                assert "domain_id" in (invalid_result.get("message") or ""), invalid_result
                assert invalid_result["data_impact"] == "none", invalid_result
                assert not committed_snapshot(), "Invalid configuration committed data"
                code, invalid_stop, _ = http_json(
                    base_url, "POST", f"/api/tasks/{invalid_task_id}/operations",
                    {"kind": "stop", "parameters": {}}, idem_key="local-invalid-stop")
                assert code == 202 and wait_op(
                    invalid_stop["data"]["operation_id"], invalid_task_id)["state"] == "succeeded"
                invalid_summary_config = json.loads(json.dumps(task_cfg))
                invalid_summary_config["name"] = "rel-invalid-mcap-summary"
                invalid_summary_config["pipelines"][0]["storage"]["config"]["summary"] = False
                code, summary_created, _ = http_json(
                    base_url, "POST", "/api/tasks", invalid_summary_config, idem_key="summary-create")
                assert code == 201, summary_created
                summary_task_id = summary_created["data"]["task_id"]
                code, summary_start, _ = http_json(
                    base_url, "POST", f"/api/tasks/{summary_task_id}/operations",
                    {"kind": "start", "parameters": {}}, idem_key="summary-start")
                assert code == 202, summary_start
                invalid_summary_result = wait_op(summary_start["data"]["operation_id"], summary_task_id)
                assert invalid_summary_result["state"] == "failed", invalid_summary_result
                assert "summary" in (invalid_summary_result.get("message") or "").lower(), invalid_summary_result
                assert invalid_summary_result["data_impact"] == "none", invalid_summary_result
                assert not committed_snapshot(), "Invalid Summary configuration committed data"
                code, summary_stop, _ = http_json(
                    base_url, "POST", f"/api/tasks/{summary_task_id}/operations",
                    {"kind": "stop", "parameters": {}}, idem_key="summary-stop")
                assert code == 202 and wait_op(
                    summary_stop["data"]["operation_id"], summary_task_id)["state"] == "succeeded"
                code, created, _ = http_json(base_url, "POST", "/api/tasks", task_cfg,
                                             idem_key="local-create")
                assert code == 201, created
                local_task_id = created["data"]["task_id"]
                code, op, _ = http_json(base_url, "POST", f"/api/tasks/{local_task_id}/operations",
                                        {"kind": "start", "parameters": {}}, idem_key="local-start")
                assert code == 202 and wait_op(op["data"]["operation_id"], local_task_id)["state"] == "succeeded"
                # Start acceptance is not DDS discovery completion. Wait for
                # actual Record admission rather than a fixed sleep.
                deadline = time.monotonic() + 10.0
                while time.monotonic() < deadline:
                    if ros_pub is not None and ros_pub.poll() is not None:
                        raise RuntimeError("REL-3 publisher exited before local recording")
                    code, local_runtime, _ = http_json(
                        base_url, "GET", f"/api/tasks/{local_task_id}/runtime")
                    assert code == 200, local_runtime
                    if any(int(p["admission"]["accepted_records"]) > 0
                           for p in local_runtime["data"]["pipelines"]):
                        break
                    time.sleep(0.1)
                else:
                    raise RuntimeError(f"Default launcher admitted no records: {local_runtime}")
                code, op, _ = http_json(base_url, "POST", f"/api/tasks/{local_task_id}/operations",
                                        {"kind": "stop", "parameters": {}}, idem_key="local-stop")
                assert code == 202 and wait_op(op["data"]["operation_id"], local_task_id)["state"] == "succeeded"
                local_snapshot = committed_snapshot()
                assert local_snapshot, "Default launcher did not record data"
            else:
                code, task, _ = http_json(base_url, "GET", f"/api/tasks/{local_task_id}")
                assert code == 200 and task["data"]["desired_state"] == "stopped"
                assert committed_snapshot() == local_snapshot
            daemon.terminate()
            output, _ = daemon.communicate(timeout=35)
            assert daemon.returncode == 0, output
            daemon = None

        api_latencies_ms.sort()
        p50 = statistics.median(api_latencies_ms)
        p99 = api_latencies_ms[min(len(api_latencies_ms) - 1, int(len(api_latencies_ms) * 0.99))]
        p999 = api_latencies_ms[-1]
        throughput_mb_s = (total_committed_bytes / (1024.0 * 1024.0)) / rec_elapsed_s
        result = {
            "status": "passed",
            "ros_distro": ROS_DISTRO,
            "committed_mcap_data_before_restart": len(data_items),
            "total_committed_physical_bytes": total_committed_bytes,
            "sustained_committed_mb_per_s": round(throughput_mb_s, 2),
            "max_accepted_records_observed": max_accepted_records,
            "queue_hwm": {"records": queue_rec_hwm, "bytes": queue_bytes_hwm},
            "mcap_download_bytes": len(full_bytes),
            "range_206_verified": True,
            "ros2_bag_info_verified": True,
            "strict_mcap_summary_checks": summary_checks,
            "invalid_mcap_summary_operation": invalid_summary_result,
            "sigkill_restart_ready_ms": restart_ready_ms,
            "sigkill_restart_task_stopped": True,
            "rolling_retention": rolling_result,
            "committed_data_loss_count": len(missing),
            "committed_file_change_count": len(changed),
            "committed_recovery_before": before_restart,
            "committed_recovery_after": after_restart,
            "mid_download_disconnect_lease_release_and_reset": True,
            "api_latency_ms": {
                "samples": len(api_latencies_ms),
                "p50": round(p50, 2),
                "p99": round(p99, 2),
                "p999_max": round(p999, 2),
            },
            "process_hwm": {
                "rss_bytes_max": max(rss_samples),
                "open_fds_max": max(fd_samples),
                "threads_max": max(thread_samples),
            },
            "sigterm_clean_exit_code": 0,
            "local_launcher_default_recording_and_relocated_restart": True,
            "local_launcher_duplicate_instance_rejected": True,
            "invalid_ros_domain": {
                "create_status": 201,
                "start_result": invalid_result,
                "stop_succeeded": True,
            },
        }
        print(f"  Installed ROS 2 -> MCAP workload, ros2 bag info & restart check PASSED: {json.dumps(result)}")
        return result
    finally:
        if ros_pub and ros_pub.poll() is None:
            ros_pub.terminate()
            try:
                ros_pub.wait(timeout=3)
            except subprocess.TimeoutExpired:
                ros_pub.kill()
        if daemon and daemon.poll() is None:
            daemon.kill()
            daemon.wait(timeout=5)
        chmod_tree_rw(tmp)
        shutil.rmtree(tmp, ignore_errors=True)


def main() -> int:
    if not __debug__:
        raise RuntimeError("Release verification requires Python without optimization")
    global BUILD_DIR, RELEASE_NAME, ARCH, ROS_DISTRO, ROS_DOMAIN_ID, OUT_DIR, BUILD_JOBS, DROGON_SOURCE, JSON_LICENSE, DROGON_BUILD_DIR, EXTERNAL_PUBLISHER, EXPORT_MCAP
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", default=str(BUILD_DIR))
    parser.add_argument("--ros-distro", default="humble", choices=["humble", "jazzy"])
    parser.add_argument("--arch", choices=["amd64", "arm64"], help="Native target architecture (default: host)")
    parser.add_argument("--domain-id", type=int, default=53)
    parser.add_argument("--output-dir", default=str(OUT_DIR))
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--drogon-source", type=Path)
    parser.add_argument("--drogon-build-dir", type=Path)
    parser.add_argument("--json-license", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--runtime-only", type=Path, help="Test an existing archive without a build tree")
    mode.add_argument("--print-release-name", action="store_true",
                      help="Print the canonical package name without building")
    parser.add_argument("--external-publisher", action="store_true")
    parser.add_argument("--export-mcap", type=Path)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    ROS_DISTRO = args.ros_distro
    ROS_DOMAIN_ID = args.domain_id
    ARCH = args.arch or native_architecture()
    if args.print_release_name:
        print(project_release_name(ROS_DISTRO, arch=ARCH))
        return 0
    if args.runtime_only:
        archive = args.runtime_only.resolve()
        RELEASE_NAME = archive.name.removesuffix(".tar.gz")
        identity = re.fullmatch(RELEASE_NAME_PATTERN, RELEASE_NAME)
        if not archive.name.endswith(".tar.gz") or identity is None or identity.group("ros") != ROS_DISTRO or identity.group("arch") != ARCH:
            parser.error("Archive name must match the target ROS distribution, architecture and release naming specification")
        validate_target_host()
        EXTERNAL_PUBLISHER = args.external_publisher
        EXPORT_MCAP = args.export_mcap
        print(json.dumps(run_installed_ros2_mcap_workload_and_restart_check(archive), indent=2))
        return 0
    if not all((args.drogon_source, args.drogon_build_dir, args.json_license)):
        parser.error("Packaging requires --drogon-source, --drogon-build-dir and --json-license")
    OUT_DIR = Path(args.output_dir).resolve()
    BUILD_JOBS = args.jobs
    DROGON_SOURCE = args.drogon_source.resolve()
    DROGON_BUILD_DIR = args.drogon_build_dir.resolve()
    JSON_LICENSE = args.json_license.resolve()
    if not OUT_DIR.is_relative_to(REPO_ROOT / "build"):
        parser.error("--output-dir must be inside the repository build tree")
    cache = (Path(args.build_dir) / "CMakeCache.txt").read_text(encoding="utf-8")
    if "CMAKE_BUILD_TYPE:STRING=Release\n" not in cache:
        parser.error("Release package requires a Release build")
    if run_checked(["git", "-C", str(REPO_ROOT), "status", "--porcelain", "--untracked-files=no"]).strip():
        parser.error("Release package requires a clean tracked source tree")
    BUILD_DIR = Path(args.build_dir).resolve()
    ROS_DISTRO = args.ros_distro
    ROS_DOMAIN_ID = args.domain_id
    RELEASE_NAME = project_release_name(ROS_DISTRO, arch=ARCH)
    report_path = OUT_DIR / f"{RELEASE_NAME}.verification.json"
    if report_path.exists() or (OUT_DIR / f"{RELEASE_NAME}.tar.gz").exists():
        raise RuntimeError("Use a new output directory; existing release evidence is immutable")
    prepare_release_build()
    stage_dir, tarball, digest = stage_release_package()
    oot = replay_out_of_tree_sdk(tarball)
    runtime = run_installed_ros2_mcap_workload_and_restart_check(tarball)
    if clean_commit(REPO_ROOT) != BUILD_EVIDENCE["source_commit"]:
        raise RuntimeError("Source changed during release verification")
    report = {
        "release_name": RELEASE_NAME,
        "ros_distro": ROS_DISTRO,
        "architecture": ARCH,
        "staged_dir": str(stage_dir.relative_to(REPO_ROOT)),
        "tarball": str(tarball.relative_to(REPO_ROOT)),
        "tarball_sha256": digest,
        "source_commit": BUILD_EVIDENCE["source_commit"],
        "out_of_tree_sdk_replay": oot,
        "installed_ros2_mcap_qualification": runtime,
    }
    if "build_container_image" in BUILD_EVIDENCE:
        report["build_container_image"] = BUILD_EVIDENCE["build_container_image"]
    if os.environ.get("GITHUB_ACTIONS") == "true":
        if os.environ["GITHUB_SHA"] != report["source_commit"]:
            raise RuntimeError("GitHub Actions SHA does not match release source")
        report["ci"] = {
            "run_id": os.environ["GITHUB_RUN_ID"],
            "run_attempt": os.environ["GITHUB_RUN_ATTEMPT"],
        }
    temporary_report = report_path.with_suffix(".tmp")
    temporary_report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    temporary_report.replace(report_path)
    (OUT_DIR / f"{RELEASE_NAME}.tar.gz.sha256").write_text(f"{digest}  {tarball.name}\n", encoding="utf-8")
    print(f"[REL] Wrote verification report to {report_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
