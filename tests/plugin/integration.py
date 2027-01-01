"""Install, relocate and exercise external consumers in clean build trees."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from compatibility.errors import verify_errors
from compatibility.release import check_install
from compatibility.text import verify_text


HERE = Path(__file__).resolve().parent
EXAMPLES = HERE.parents[1] / "examples/plugin"
LANGUAGES = ("c", "cpp", "python")
PACKAGES = ("scalar", "media", "demo", "analysis", "text")


def run(*args, expected=None, fails=False, source=None, diagnostic=None):
    result = subprocess.run(args, input=source, text=True, capture_output=True, timeout=120)
    if (result.returncode < 0 or (diagnostic and diagnostic not in result.stderr)
            or bool(result.returncode) != fails
            or (expected is not None and expected != result.stdout.splitlines())):
        raise RuntimeError(f"{args} returned {result.returncode}\n"
                           f"{result.stdout[-2000:]}\n{result.stderr[-3500:]}")
    return result.stdout


def build(source, work, prefix):
    extra = [f"-DPLUGIN_EXAMPLES={EXAMPLES}"] if source == HERE / "faults" else []
    run("cmake", "-S", source, "-B", work, *extra, "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_C_VISIBILITY_PRESET=hidden", "-DCMAKE_CXX_VISIBILITY_PRESET=hidden",
        f"-DCMAKE_INSTALL_LIBDIR={LIBDIR}", "-DCMAKE_INSTALL_PREFIX=" + str(prefix),
        "-DCMAKE_C_FLAGS=-Wall -Wextra -Werror -Werror=incompatible-pointer-types",
        "-DCMAKE_CXX_FLAGS=-Wall -Wextra -Werror")
    run("cmake", "--build", work, "--parallel", "4", "--target", "install")


def verify_entry(work, platform, scalar, apps):
    source = work / "entry"
    source.mkdir()
    shutil.copy(EXAMPLES / "scalar/plugins/c/twice.c", source)
    (source / "CMakeLists.txt").write_text("""
cmake_minimum_required(VERSION 3.22)
project(Independent LANGUAGES C)
find_package(Scalar CONFIG REQUIRED)
if(TARGET PkgConfig::PEAS)
  message(FATAL_ERROR "Unexpected libpeas development dependency")
endif()
get_target_property(files Scalar::Scale PLUGIN_files_0)
get_target_property(map Plugin::Plugin PLUGIN_MODULE_MAP)
add_library(scalar_c MODULE twice.c "${files}/stateless.c" "${files}/registration.o")
target_link_options(scalar_c PRIVATE "LINKER:--version-script=${map}" LINKER:-z,defs)
target_link_libraries(scalar_c PRIVATE Scalar::Services Plugin::Plugin)
if(DIRECT)
  target_link_libraries(scalar_c PRIVATE Plugin::Entry)
else()
  target_sources(scalar_c PRIVATE $<TARGET_OBJECTS:Plugin::Entry>)
endif()
""")
    for mode in ("ON", "OFF", "helper"):
        directory = source / mode
        if mode == "helper":
            directory = apps / "plugins"
        else:
            run("cmake", "-S", source, "-B", directory, "-DDIRECT=" + mode)
            run("cmake", "--build", directory)
            shutil.copy(apps / "plugins/scalar_c.plugin", directory)
            run(platform / "bin/plugin-check", directory, expected=["1 plugins checked"])
        run("nm", "-D", "--defined-only", "--format=just-symbols", directory / "libscalar_c.so",
            expected=["peas_register_types"])
        run(platform / "bin/plugin-run", "--prefix", scalar, apps / "bin/scalar_example",
            directory, "scalar_c", expected=["42"])


def verify_exports(platform):
    expected = """
        manager_create manager_destroy register_interface activate deactivate
        rescan visit acquire release is_drained last_error context_push context_pop
        context_iteration register_extension get_instance_data
    """.split()
    symbols = run("nm", "-D", "--defined-only", "--format=just-symbols",
                  platform / LIBDIR / "libplugin.so.1")
    if set(symbols.splitlines()) != {"plugin_" + name for name in expected}:
        raise ValueError("Unexpected platform exports")


def verify_headers(paths):
    dirs = [p / "include" for p in paths]
    for language, compiler, std in [("c", "cc", "c11"), ("c++", "c++", "c++17")]:
        headers = [h.relative_to(d) for d in dirs for h in sorted(d.rglob("*"))
                   if h.suffix == ".h" or (language == "c++" and h.suffix == ".hpp")]
        single = [[header] for header in headers]
        for group in (headers, list(reversed(headers)), *single):
            run(compiler, "-std=" + std, "-Wall", "-Werror", "-pedantic-errors", "-x",
                language, "-fsyntax-only", *("-I" + str(d) for d in dirs), "-",
                source="".join(f"#include <{h}>\n" for h in group) + "typedef int translation_unit_t;\n")


def inject(directory):
    for name, body in {
        "bad_static": "@staticmethod\n    def apply(x): pass",
        "bad_class": "@classmethod\n    def apply(cls, x): pass",
        "bad_async": "async def apply(self, x): pass",
        "bad_arity": "def apply(self, x, y): pass",
        "bad_import": "import nonexistent_plugin_module",
    }.items():
        for suffix in ("plugin", "py"):
            template = (directory / f"scalar_python.{suffix}").read_text()
            (directory / f"{name}.{suffix}").write_text(template.replace("scalar_python", name))
        (directory / f"_{name}.py").write_text(f"class Twice:\n    {body}\n")
    manifest = (directory / "calculator_c.plugin").read_text()
    for name, field in [("wrong_level", "Minor"), ("wrong_major", "Major")]:
        bad = manifest.replace("calculator_c", name).replace(field + "=2", field + "=1")
        (directory / f"{name}.plugin").write_text(bad)
        shutil.copy(directory / "libcalculator_c.so", directory / f"lib{name}.so")
    for suffix in ("plugin", "py"):
        template = (directory / f"scalar_python.{suffix}").read_text()
        (directory / f"gc_collect.{suffix}").write_text(template.replace("scalar_python", "gc_collect"))
    (directory / "_gc_collect.py").write_text("""
import gc
from pathlib import Path


class Twice:
    def apply(self, value):
        gc.collect()
        return len(Path(__file__).with_name("_gc_probe.released").read_bytes())
""")
    base = (directory / "scalar_c.plugin").read_text()
    (directory / "unload_parent.plugin").write_text(
        base.replace("scalar_c", "unload_parent") + "Depends=scalar_cpp;unload_failure;\n")
    (directory / "unload_failure.plugin").write_text(
        base.replace("scalar_c", "unload_failure") + "Depends=scalar_c;\n")


def exercise(platform, packages, apps):
    plugins = apps / "plugins"
    launch = [platform / "bin/plugin-run"]
    for package in packages:
        launch.extend(["--prefix", package])
    for package in packages:
        if package.name == "text":
            run(*launch, apps / "bin/text_example", plugins, expected=[
                f"format_{language}_{level}" for language in LANGUAGES for level in (0, 1)])
        checker = platform / "share/plugin/tools/check_interface.py"
        gir, = (package / "share/gir-1.0").glob("*.gir")
        command = [*launch, sys.executable, checker, HERE / (package.name + ".json")]
        run(*command, gir)
        if package.name == "text":
            corrupt = apps / "bad-text.gir"
            corrupt.write_text(gir.read_text().replace('nullable="1"', 'nullable="0"'))
            run(*command, corrupt, fails=True, diagnostic="ValueError:")
        if package.name == "media":
            corrupt = apps / "wrong.gir"
            corrupt.write_text(gir.read_text().replace('name="mul"', 'name="sum"'))
            run(*command, corrupt, fails=True, diagnostic="ValueError:")
            corrupt.write_text(gir.read_text().replace('direction="out"', 'direction="in"'))
            run(*command, corrupt, fails=True, diagnostic="ValueError:")
    isolated = apps / "isolated"
    isolated.mkdir()
    processor = apps / "bin/process_bytes"
    before = hashlib.sha256(processor.read_bytes()).digest()
    run(*launch, processor, isolated, expected=["missing"], fails=True)
    for name in ("sort_bytes.plugin", "libsort_bytes.so"):
        shutil.copy(plugins / name, isolated)
    run(*launch, processor, isolated, expected=["0 3 4 sum=7"])
    if hashlib.sha256(processor.read_bytes()).digest() != before:
        raise ValueError("Consumer changed during deployment")
    for lang in LANGUAGES:
        flags = ["--python"] if lang == "python" else []
        directory = apps / lang
        directory.mkdir()
        for item in plugins.glob(f"*scalar_{lang}.*"):
            shutil.copy(item, directory)
        run(*launch, apps / "bin/scalar_example", directory, "scalar_" + lang, *flags, expected=["42"])
        run(*launch, apps / "bin/scalar_example", plugins, "scalar_" + lang, *flags, expected=["42"])
    run(*launch, apps / "bin/media_example", plugins, expected=[
        f"{lang} calculator, processor, request and subscription passed" for lang in LANGUAGES])
    run(*launch, apps / "bin/cross_package", plugins, expected=[
        f"flow_{row} math_{col} {number}" for row in (*LANGUAGES, "fixed")
        for col, number in zip(LANGUAGES, (111, 124, 105))])
    run(*launch, apps / "bin/analysis_example", plugins,
        expected=[f"stats_{lang} 2 9" for lang in LANGUAGES])
    media = apps.parent / "media"
    run(*launch, sys.executable, "-c", """
from pathlib import Path
import media_calculator
import plugin.registration
from gi.repository import Media
for path in (media_calculator.__file__, plugin.registration.__file__, Media.__path__[0]):
    print(Path(path).resolve())
""", expected=[str(media / "share/plugin/python/media_calculator.py"),
               str(platform / "share/plugin/python/plugin/registration.py"),
               str(media / LIBDIR / "girepository-1.0/Media-2.0.typelib")])
    # A fresh process must not silently borrow a missing Python adapter or typelib.
    for relative, reason in [
        (f"{LIBDIR}/girepository-1.0/Media-2.0.typelib", "Namespace Media"),
        ("share/plugin/python/media_calculator.py", "No module named 'media_calculator'"),
        (f"{LIBDIR}/libmedia.so.2", "libmedia.so.2:"),
    ]:
        required = media / relative
        saved = required.with_suffix(".absent")
        required.rename(saved)
        try:
            run(*launch, apps / "bin/media_example", plugins, fails=True, diagnostic=reason)
        finally:
            saved.rename(required)
    run(*launch, apps / "bin/cross_errors", plugins, expected=[])
    run(*launch, apps / "bin/borrow", plugins, expected=[])
    inject(plugins)
    run(platform / "bin/plugin-check", plugins, fails=True, diagnostic="Missing")
    run(*launch, apps / "bin/rollback", plugins, expected=[])
    run(*launch, apps / "bin/faults", plugins, "nested", fails=True,
        diagnostic="Active subscription destroyed outside")
    run(*launch, apps / "bin/faults", plugins, expected=[
        "errors: 11 13 0 construction version signature import",
        "retained completed task", "events: overflow retry quarantine"])


def verify_author_package(work, platform, apps, packages):
    project = work / "author"
    shutil.copytree(EXAMPLES / "scalar/plugins/python", project)
    package = project / "twice"
    package.mkdir()
    (project / "twice.py").rename(package / "__init__.py")
    config = project / "CMakeLists.txt"
    config.write_text(config.read_text().replace("twice.py", "twice"))
    tree = work / "package-build"
    run("cmake", "-S", project, "-B", tree)
    source = package / "helper.py"
    staged = tree / "plugins/_scalar_python/helper.py"
    for value in ("VALUE = 10", "VALUE = 21", None):
        if value is None:
            source.unlink()
        else:
            source.write_text(value)
        run("cmake", "--build", tree)
        if (staged.read_text() if staged.exists() else None) != value:
            raise ValueError("Stale Python package")
    run(platform / "bin/plugin-check", tree / "plugins", expected=["1 plugins checked"])
    run(platform / "bin/plugin-run", "--prefix", packages[0], apps / "bin/scalar_example",
        tree / "plugins", "scalar_python", "--python", expected=["42"])

    prefix = work / "author-stage"
    run("cmake", "--install", tree, "--prefix", prefix)
    config.write_text(config.read_text().replace("SOURCE twice ", "SOURCE twice.py "))
    shutil.copy(package / "__init__.py", project / "twice.py")
    run("cmake", "--build", tree)
    run(platform / "bin/plugin-check", tree / "plugins", expected=["1 plugins checked"])
    run("cmake", "--install", tree, "--prefix", prefix, fails=True, diagnostic="Conflicting installed")
    config.write_text(config.read_text().replace("SOURCE twice.py ", "SOURCE twice "))
    run("cmake", "--build", tree)
    run(platform / "bin/plugin-check", tree / "plugins", expected=["1 plugins checked"])


def verify_python_entry(work, platform, apps, scalar):
    root = work / "entry"
    directory = root / "plugins"
    package = directory / "scalar_python"
    package.mkdir(parents=True)
    for name in ("scalar_python.plugin", "scalar_python.py", "_scalar_python.py"):
        shutil.copy(apps / "plugins" / name, directory)
    checker = platform / "bin/plugin-check"
    launch = [platform / "bin/plugin-run", "--prefix", scalar, apps / "bin/scalar_example",
              directory, "scalar_python", "--python"]
    run(*launch, expected=["42"])  # A directory without __init__.py is harmless.
    entry = directory / "scalar_python.py"
    original = entry.read_text()
    for path, marker in ((entry, "file"), (package / "__init__.py", "package")):
        path.write_text(f"from pathlib import Path\nPath({str(root / marker)!r}).touch()\n" + original)
    for command in ([checker, directory], [platform / "bin/plugin-pack", root, work / "bad.tar.xz"],
                    launch):
        run(*command, fails=True, diagnostic="Ambiguous Python entry")
    if (root / "file").exists() or (root / "package").exists():
        raise AssertionError("An ambiguous entry ran")
    entry.unlink()
    run(checker, directory, fails=True, diagnostic="Missing generated Python entry")
    manifest = directory / "scalar_python.plugin"
    manifest.write_text(manifest.read_text().replace("X-Author=_scalar_python\n", ""))
    (package / "__init__.py").write_text(original.split("\n", 1)[1])
    run(checker, directory, expected=["1 plugins checked"])
    run(*launch, expected=["42"])


def verify_sparse(work):
    source = work / "sparse"
    shutil.copytree(EXAMPLES / "scalar/interface", source)
    config = source / "CMakeLists.txt"
    config.write_text(config.read_text().replace("VERSION 1.0", "VERSION 1.100000 VERSIONS 0 100000"))
    record = source / "abi/scale.json"
    approved = json.loads(record.read_text())
    approved["versions"].append(100000)
    record.write_text(json.dumps(approved))
    prefix = work / "sparse-install"
    build(source, work / "sparse-build", prefix)
    levels = {item.name for item in (prefix / LIBDIR / "scalar/scale").iterdir()}
    if levels != {"0", "100000"}:
        raise ValueError(f"Unexpected bridge versions: {levels}")
    run(sys.executable, "-c", """
import ctypes as c
import sys
lib = c.CDLL(sys.argv[1])
table = c.c_void_p()
for level in (0, 1, 100000):
    status = lib.scalar_scale_query(1, level, 1, c.sizeof(table), c.byref(table))
    print(level, status, bool(table))
""", prefix / LIBDIR / "libscalar.so", expected=["0 0 True", "1 6 False", "100000 0 True"])
    orphan = source / "abi/orphan.json"
    shutil.copy(record, orphan)
    run("cmake", "-S", source, "-B", work / "sparse-build", fails=True,
        diagnostic="Missing approved interface")


def installed_tools(work, platform):
    probe = work / "locate"
    probe.mkdir()
    (probe / "CMakeLists.txt").write_text("""cmake_minimum_required(VERSION 3.22)
project(Locate LANGUAGES C)
find_package(Plugin CONFIG REQUIRED NO_DEFAULT_PATH PATHS "${CONFIG_PATH}")
get_target_property(tools Plugin::Plugin PLUGIN_TOOLS)
file(WRITE "${CMAKE_BINARY_DIR}/tools" "${tools}")
""")
    output = probe / "build"
    run("cmake", "-S", probe, "-B", output,
        f"-DCONFIG_PATH={platform / LIBDIR / 'cmake/Plugin'}")
    tools = Path((output / "tools").read_text()).resolve()
    if not tools.is_relative_to(platform.resolve()):
        raise ValueError(f"Development tools outside the installed prefix: {tools}")
    return tools


def integration(options, work):
    stage = work / "staging"
    platform = stage / "platform"
    apps = stage / "apps"
    packages = [stage / name for name in PACKAGES]
    if options.platform:
        shutil.copytree(options.platform, platform, symlinks=True)
    else:
        run("cmake", "--install", options.build, "--prefix", platform)
    if not (platform / "bin/plugin-check").is_file():
        raise FileNotFoundError("Missing Tools component: plugin-check")
    run(sys.executable, HERE / "compatibility/schema.py", "--examples", EXAMPLES,
        "--tools", installed_tools(work, platform))
    paths = [platform, *packages]
    os.environ["CMAKE_PREFIX_PATH"] = os.pathsep.join(str(p / LIBDIR / "cmake") for p in paths)
    inherited = os.environ.get("LD_LIBRARY_PATH", "")
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join([*(str(p / LIBDIR) for p in paths), inherited])
    os.environ["LD_BIND_NOW"] = "1"
    for name, package in zip(PACKAGES, packages):
        build(EXAMPLES / name / "interface", work / name / "interface", package)
        modules = ["plugins/" + lang for lang in LANGUAGES] if name in ("scalar", "text") else ["plugins"]
        for component in modules + ["application"]:
            build(EXAMPLES / name / component, work / name / component, apps)
        print(name, "installed", flush=True)
    check_install(run, work, EXAMPLES, platform,
                  packages[0] / LIBDIR / "girepository-1.0/Scalar-1.0.typelib")
    verify_entry(work, platform, packages[0], apps)
    verify_errors(run, build, EXAMPLES, work, platform, LIBDIR)
    verify_text(run, build, EXAMPLES, work, platform, packages[-1], apps, LIBDIR)
    verify_sparse(work)
    verify_author_package(work, platform, apps, packages)
    verify_python_entry(work, platform, apps, packages[0])
    verify_headers(paths)
    verify_exports(platform)
    for package in packages:
        expected = set((HERE / "exports" / package.name).read_text().splitlines())
        library = package / LIBDIR / f"lib{package.name}.so"
        actual = set(run("nm", "-D", "--defined-only", "--format=just-symbols", library).splitlines())
        if actual != expected:
            raise ValueError(f"Export mismatch in {package.name}: {actual ^ expected}")
    bad = work / "negative"
    shutil.copytree(EXAMPLES / "scalar/plugins/cpp", bad)
    for file in [bad / "twice.cpp", bad / "twice.hpp"]:
        file.write_text(file.read_text().replace("int32_t", "int64_t"))
    run("cmake", "-S", bad, "-B", bad / "build")
    run("cmake", "--build", bad / "build", fails=True, diagnostic="Unexpected plugin method signature")
    checker = platform / "bin/plugin-check"
    run(checker, apps / "plugins", expected=["33 plugins checked"])
    run(checker, apps / "plugins", apps / "plugins", expected=["33 plugins checked"])
    link = work / "linked/plugins"
    link.mkdir(parents=True)
    (link / "group").symlink_to(apps / "plugins", target_is_directory=True)
    run(checker, link, expected=["33 plugins checked"])
    run(checker, link, link / "group", expected=["33 plugins checked"])
    run(platform / "bin/plugin-run", "--prefix", packages[0], apps / "bin/scalar_example",
        link, "scalar_python", "--python", expected=["42"])
    run(platform / "bin/plugin-pack", link.parent, work / "linked.tar.xz",
        fails=True, diagnostic="Non-relocatable")
    duplicate = work / "duplicate"
    duplicate.mkdir()
    for name in ("libscalar_c.so", "scalar_c.plugin"):
        shutil.copy(apps / "plugins" / name, duplicate)
    run(checker, apps / "plugins", duplicate, fails=True, diagnostic="Duplicate plugin ID")
    deep = work / "deep"
    child = deep / "group" / "nested"
    child.mkdir(parents=True)
    for name in ("libscalar_c.so", "scalar_c.plugin"):
        shutil.copy(apps / "plugins" / name, child)
    run(checker, deep, fails=True, diagnostic="discovery depth")
    run(checker, child.parent, expected=["1 plugins checked"])
    run(checker, deep, child, expected=["1 plugins checked"])
    missing = work / "missing"
    missing.mkdir()
    for name in ("scalar_python.plugin", "scalar_python.py"):
        shutil.copy(apps / "plugins" / name, missing)
    run(checker, missing, fails=True, diagnostic="Python author")
    shutil.copy(apps / "plugins/_scalar_python.py", missing)
    (missing / "_scalar_python").mkdir()
    (missing / "_scalar_python/__init__.py").touch()
    run(checker, missing, fails=True, diagnostic="Python author")
    sentinel = work / "imported"
    (missing / "_scalar_python/__init__.py").write_text(
        f"from pathlib import Path\nPath({str(sentinel)!r}).touch()\n")
    run(platform / "bin/plugin-run", "--prefix", packages[0], apps / "bin/scalar_example",
        missing, "scalar_python", "--python", fails=True, diagnostic="Python author")
    if sentinel.exists():
        raise AssertionError("Executed an ambiguous author")
    copy = work / "invalid"
    copy.mkdir()
    manifest = apps / "plugins/scalar_c.plugin"
    artifact = apps / "plugins/libscalar_c.so"
    shutil.copy(artifact, copy)
    target = copy / manifest.name
    target.write_text(manifest.read_text() + "Loader=python\n")
    run(checker, copy, fails=True, diagnostic="Loader mismatch")
    shutil.copy(manifest, copy)
    with (copy / artifact.name).open("r+b") as stream:
        stream.seek(18)
        stream.write(bytes(2))
    run(checker, copy, fails=True, diagnostic="shared object")
    build(HERE / "faults", work / "faults", apps)
    destination = work / "relocated"
    stage.rename(destination)
    os.environ["LD_LIBRARY_PATH"] = inherited
    del os.environ["CMAKE_PREFIX_PATH"]
    for variable in ("PYTHONHOME", "PYTHONPATH", "GI_TYPELIB_PATH", "PEAS_PLUGIN_LOADERS_DIR"):
        os.environ.pop(variable, None)
    os.environ.update(PYTHONNOUSERSITE="1", PYTHONDONTWRITEBYTECODE="1")
    exercise(destination / "platform", [destination / p for p in PACKAGES], destination / "apps")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    inputs = parser.add_mutually_exclusive_group(required=True)
    inputs.add_argument("build", nargs="?", type=Path)
    inputs.add_argument("--platform", type=Path, help="Installed platform prefix")
    parser.add_argument("--examples", type=Path, default=EXAMPLES)
    parser.add_argument("--libdir", choices=("lib", "lib64"), default="lib")
    options = parser.parse_args()
    EXAMPLES = options.examples.resolve()
    LIBDIR = options.libdir
    with tempfile.TemporaryDirectory(dir=options.build) as scratch:
        integration(options, Path(scratch))
