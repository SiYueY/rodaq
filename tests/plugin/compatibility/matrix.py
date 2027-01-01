"""Create new specimen sets explicitly. Verification never invokes a compiler."""
import argparse
import hashlib
import json
from itertools import product
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
MEDIA = HERE.parents[2] / "examples/plugin/media/interface"
LEVELS = range(3)


def hashes(directory):
    return "".join(f"{hashlib.sha256(path.read_bytes()).hexdigest()}  {path.relative_to(directory)}\n"
                   for path in sorted(directory.rglob("*")) if path.is_file()
                   and path != directory / "SHA256SUMS")


def build(source, output, prefix, minor):
    subprocess.run(["cmake", "-S", source, "-B", output, "-DCMAKE_BUILD_TYPE=Release",
                    f"-DMINOR={minor}", "-DCMAKE_INSTALL_LIBDIR=lib",
                    f"-DCMAKE_INSTALL_PREFIX={prefix}"], check=True)
    subprocess.run(["cmake", "--build", output, "-j4", "--target", "install"], check=True)


def create(destination, platform, work):
    destination.mkdir()
    shutil.copytree(platform, destination / "platform", symlinks=True)
    for minor in LEVELS:
        prefix = destination / str(minor)
        stage = work / str(minor)
        api = stage / "include/media"
        api.mkdir(parents=True)
        for header in ("views.hpp", "types.h"):
            shutil.copy(MEDIA / "include/media" / header, api)
        lines = ["#include <media/types.h>", "typedef struct media_calculator_ops {"]
        for name in ("add", "sub", "mul")[:minor + 1]:
            lines.append(f"  int32_t (*{name})(void *, int32_t, int32_t, int64_t *);")
        (api / "calculator.h").write_text("\n".join(lines + ["} media_calculator_ops_t;"]) + "\n")
        approved = json.loads((MEDIA / "abi/calculator.json").read_text())
        approved["versions"] = list(range(minor + 1))
        approved["methods"] = approved["methods"][:minor + 1]
        (stage / "abi").mkdir()
        (stage / "abi/calculator.json").write_text(json.dumps(approved))
        since = ",".join(map(str, range(minor + 1)))
        (stage / "CMakeLists.txt").write_text(f"""cmake_minimum_required(VERSION 3.22)
project(Specimen LANGUAGES C)
find_package(Plugin CONFIG REQUIRED)
plugin_add_interface(Calculator PACKAGE Media VERSION 2.{minor} ID com.example.media.Calculator
  VERSIONS {" ".join(map(str, range(minor + 1)))} INDEX 1 INSTANCE SHARED API include/media/calculator.h SINCE {since}
  ERRORS 11 10 15 14 13 16 ERROR_TYPE media::Error CONSUMER_ERROR media::Error
  OBJECTS MediaPacket OBJECT_HEADER types.h)
""")
        shutil.copy(api / "types.h", stage)
        os.environ["CMAKE_PREFIX_PATH"] = f"{platform}:{prefix}"
        build(stage, stage / "build", prefix, minor)
        build(HERE, stage / "consumers", prefix, minor)
    (destination / "SHA256SUMS").write_text(hashes(destination))


def verify(baseline, current, runtime_only):
    for directory in (baseline, current):
        if (directory / "SHA256SUMS").read_text() != hashes(directory):
            raise ValueError(f"Modified artifact: {directory}")
    inherited = os.environ.get("LD_LIBRARY_PATH", "")
    runtimes = list(dict.fromkeys([baseline, current]))
    sources = [baseline] if runtime_only else runtimes
    binaries = list(product(sources, LEVELS))
    for app, lib, module, runtime in product(binaries, binaries, binaries, runtimes):
        verify_combination(app, lib, module, runtime, inherited)


def verify_combination(application, library, implementation, runtime, inherited):
    host_root, host = application
    library_root, service = library
    module_root, module = implementation
    app = host_root / str(host) / "bin/probe"
    plugins = module_root / str(module) / "plugins"
    lib = library_root / str(service) / "lib"
    env = dict(os.environ, LD_BIND_NOW="1", LD_DEBUG="libs",
               LD_LIBRARY_PATH=f"{runtime}/platform/lib:{lib}:{inherited}")
    result = subprocess.run([app, plugins], text=True, capture_output=True, env=env,
                            timeout=5, check=True)
    loaded = {Path(line.split("calling init: ")[1].strip()).resolve()
              for line in result.stderr.splitlines() if "calling init: " in line}
    for prefix, pattern in [(runtime / "platform/lib", "libplugin.so.1"),
                            (lib, "libmedia.so.2")]:
        if not any(path.resolve() in loaded for path in prefix.glob(pattern)):
            raise ValueError(f"Unexpected runtime path for {prefix}/{pattern}")
    if ((plugins / "libarithmetic.so").resolve() in loaded) != (module <= service):
        raise ValueError(f"Incorrect admission of {plugins} against {lib}")
    actual = result.stdout.splitlines()
    expected = ["11", "3", "28"][:min(host, module) + 1]
    if module > service:
        expected = ["rejected"]
    elif host > module:
        expected.append("unsupported")
    if expected != actual:
        raise ValueError((host, service, module, runtime, expected, actual))
    print(host_root.name, host, library_root.name, service, module_root.name, module,
          runtime.name, *actual)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["capture", "verify"])
    parser.add_argument("baseline", type=Path)
    parser.add_argument("other", type=Path)
    parser.add_argument("--runtime-only", action="store_true")
    parser.add_argument("--examples", type=Path, help="Installed examples/plugin for capture")
    args = parser.parse_args()
    if args.action == "capture":
        if args.examples:
            MEDIA = args.examples.resolve() / "media/interface"
        if not (MEDIA / "abi/calculator.json").is_file():
            parser.error("Missing Media example. Specify --examples PATH for capture.")
        with tempfile.TemporaryDirectory() as scratch:
            create(args.baseline.resolve(), args.other.resolve(), Path(scratch))
    else:
        verify(args.baseline.resolve(), args.other.resolve(), args.runtime_only)
