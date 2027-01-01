"""A third-party package whose smallest status is neither INVALID nor UNSUPPORTED."""
import json
import os
from pathlib import Path
import shutil


def verify_errors(run, build, examples, work, platform, libdir):
    root = work / "domain"
    shutil.copytree(examples / "scalar", root)
    package = root / "interface"
    baseline = package / "abi/scale.json"
    record = json.loads(baseline.read_text())
    record["errors"] = [3, 4, 2, 1, 5, 6]
    baseline.write_text(json.dumps(record))
    config = package / "CMakeLists.txt"
    config.write_text(config.read_text().replace(
        "INDEX 1", 'INDEX 1 ERRORS 3 4 2 1 5 6 ERROR_TYPE plugin::PluginError '
        'PYTHON_SUPPORT "def convert(x): return x\\ndef translate_error(x): return x.args[0]"'))
    authors = root / "plugins"
    c = authors / "c/twice.c"
    c.write_text(c.read_text().replace("return PLUGIN_OK;", "return input;"))
    header = authors / "cpp/twice.hpp"
    header.write_text("#include <plugin/plugin_error.hpp>\n" + header.read_text())
    cpp = authors / "cpp/twice.cpp"
    cpp.write_text(cpp.read_text().replace("return static_cast<std::int64_t>(input) * 2;",
                                          'throw plugin::PluginError(input, "Test");'))
    (authors / "python/twice.py").write_text(
        "class Twice:\n    def apply(self, value):\n"
        "        raise ValueError({8: True, 9: 0, 10: None}.get(value, value))\n")
    shutil.copyfile(Path(__file__).with_suffix(".cpp"), root / "application/main.cpp")
    install = root / "prefix"
    previous = os.environ["CMAKE_PREFIX_PATH"]
    os.environ["CMAKE_PREFIX_PATH"] = os.pathsep.join(
        str(p / libdir / "cmake") for p in (install, platform))
    try:
        build(package, root / "build", install)
        for part in ("plugins/c", "plugins/cpp", "plugins/python", "application"):
            build(root / part, root / "consumer" / part, install)
        run(platform / "bin/plugin-run", "--prefix", install,
            install / "bin/scalar_example", install / "plugins", expected=["1", "1", "1"])
    finally:
        os.environ["CMAKE_PREFIX_PATH"] = previous
