"""Exercise actual compiler views and the configure/build/install boundary."""
import hashlib
from itertools import product
import os
import shutil


def snapshot(prefix):
    return {path.relative_to(prefix): (path.readlink() if path.is_symlink()
                                      else hashlib.sha256(path.read_bytes()).digest())
            for path in prefix.rglob("*") if path.is_symlink() or path.is_file()}


def check_route(run, tree, item, route, operation, replacement, prefix, expected):
    build = ("cmake", "--build", tree, "-j4")
    install = ("cmake", "--install", tree)
    commands = {"direct": (install,), "default": (build, install),
                "install": ((*build, "--target", "install"),)}
    data = item.read_bytes()
    times = item.stat()
    if operation == "Missing":
        item.unlink()
    else:
        item.write_bytes(replacement if replacement is not None else data + b"changed")

    # Only a real build can repair a missing product. A substituted product
    # with a newer timestamp must never be accepted by a no-op build.
    repair = route != "direct" and operation == "Missing"
    for command in commands[route]:
        if repair:
            run(*command)
        else:
            run(*command, fails=True, diagnostic=operation)
    if repair:
        if item.read_bytes() != data:
            raise AssertionError(f"Failed to regenerate {item}")
    else:
        item.write_bytes(data)
        os.utime(item, ns=(times.st_atime_ns, times.st_mtime_ns))
    if snapshot(prefix) != expected or (not expected and list(prefix.rglob("*"))):
        raise AssertionError(f"Unexpected installation after {route} {operation} {item}")


def check_preflight(run, source, tree, prefix, scalar):
    baseline = snapshot(prefix)
    saved = tree.parent / "previous"
    inputs = (tree / "include/media/visibility.h", tree / "MediaConfig.cmake",
              source / "media_support.py", tree / "generated/media/calculator/calculator_interface.h")
    products = (tree / "libmedia.so.2", tree / "Media-2.0.gir", tree / "Media-2.0.typelib",
                next(tree.rglob("media_calculator_bridge_2.dir/**/registration.c.o")))
    cases = 0
    for item in inputs + products:
        replacement = scalar.read_bytes() if item.suffix == ".typelib" else None
        routes = ("direct", "default", "install") if item in products else ("direct",)
        for operation, route, existing in product(("Missing", "Stale"), routes, (True, False)):
            if not existing:
                prefix.rename(saved)
            repair = operation == "Missing" and route != "direct"
            check_route(run, tree, item, route, operation, replacement, prefix,
                        baseline if existing or repair else {})
            if not existing:
                if prefix.exists():
                    shutil.rmtree(prefix)
                saved.rename(prefix)
            cases += 1
    print(f"Installation checks: {cases} distinct cases", flush=True)


def check_incremental(run, source, tree, prefix):
    build = ("cmake", "--build", tree, "-j4")
    install = ("cmake", "--install", tree)
    records = {p: p.stat().st_mtime_ns for p in tree.rglob("*.plugin-sha256")}
    run(*build)
    run(*build)
    support = source / "media_support.py"
    support.write_text(support.read_text() + "# updated script\n")
    run(*build)
    run(*install)
    if not records or any(p.stat().st_mtime_ns != stamp for p, stamp in records.items()):
        raise AssertionError("Unexpected production after a script-only change")
    if (prefix / "share/plugin/python/media_support.py").read_bytes() != support.read_bytes():
        raise AssertionError("Stale support script")

    # Rebuilding a different bridge cannot authorize a replaced typelib.
    types = tree / "Media-2.0.typelib"
    times = types.stat()
    original = types.read_bytes()
    types.write_bytes(original + b"changed")
    os.utime(types, ns=(times.st_atime_ns, times.st_mtime_ns))
    bridge = next(tree.rglob("media_calculator_bridge_2.dir/**/registration.c.o"))
    bridge.unlink()
    run(*build, "--target", "media_calculator_bridge_2")
    run(*build, fails=True, diagnostic="Stale")
    run(*install, fails=True, diagnostic="Stale")
    types.write_bytes(original)
    record = bridge.with_name(bridge.name + ".plugin-sha256")
    record.unlink()
    run(*build, fails=True, diagnostic="Missing")
    run(*install, fails=True, diagnostic="Missing")
    bridge.unlink()
    run(*build)
    run(*install)


def check_install(run, work, examples, platform, scalar):
    source = work / "guard-source"
    shutil.copytree(examples / "media/interface", source)
    tree = work / "guard-build"
    prefix = work / "guard-install"
    header = source / "include/media/calculator.h"
    lines = header.read_text().splitlines(keepends=True)
    index = next(i for i, line in enumerate(lines) if "(*add)" in line)
    pair = lines[index:index + 2]
    lines[index:index + 2] = ["#ifdef ALT_ORDER\n", *reversed(pair), "#else\n", *pair, "#endif\n"]
    header.write_text("".join(lines))
    configure = ("cmake", "-S", source, "-B", tree)
    install = ("cmake", "--install", tree, "--prefix", prefix)
    run(*configure, "-DCMAKE_C_FLAGS=-DALT_ORDER", f"-DCMAKE_INSTALL_PREFIX={prefix}")
    for target in ("media_services", "media_calculator_bridge_2"):
        run("cmake", "--build", tree, "--target", target, fails=True, diagnostic="ABI mismatch:")
    run(*configure, "-DCMAKE_C_FLAGS=")
    run("cmake", "--build", tree, "-j4")
    run(*install)
    for compiler, std, language, suffix in [
            ("cc", "c11", "c", "plugin.h"), ("c++", "c++17", "c++", "hpp")]:
        run(compiler, "-std=" + std, "-DALT_ORDER", "-I" + str(prefix / "include"),
            "-I" + str(platform / "include"), "-fsyntax-only", "-x", language, "-",
            source="#include <media/calculator" + ("_" if language == "c" else ".") + suffix + ">\n",
            fails=True, diagnostic="ABI mismatch:")
    installed = prefix / "include/media/calculator.h"
    original = installed.read_bytes()
    check_preflight(run, source, tree, prefix, scalar)
    check_incremental(run, source, tree, prefix)
    support = source / "media_support.py"
    support.write_text(support.read_text() + "# rebuilt support\n")
    prepare = source / "prepare.h"
    prepare.write_text(prepare.read_text() + "// dependency changed\n")
    run(*install, fails=True, diagnostic="Stale")
    run("cmake", "--build", tree, "-j4")
    run(*install)
    if (prefix / "share/plugin/python/media_support.py").read_bytes() != support.read_bytes():
        raise AssertionError("Stale support file after rebuild")
    header.write_text(header.read_text() + "// requires rebuild\n")
    run(*install, fails=True, diagnostic="Stale")
    if installed.read_bytes() != original:
        raise AssertionError("Stale installation changed the prefix")
    run(*configure)
    run(*install, fails=True, diagnostic="Rebuild")
    run("cmake", "--build", tree, "-j4")
    run(*install)
    if installed.read_bytes() != header.read_bytes():
        raise AssertionError("Rebuilt header missing")
