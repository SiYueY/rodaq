"""Mutate a real package while keeping its approved C ABI record read-only."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def verify(root, examples, tools):
    package = examples / "media/interface"
    api = package / "include/media/calculator.h"
    frozen = package / "abi/calculator.json"
    tool = tools / "generate_interface.py"
    for component, paths in [("Examples", (api, frozen)),
                             ("Development", (tool, tools / "contract.py"))]:
        for path in paths:
            if not path.is_file():
                raise FileNotFoundError(f"Missing {component} resource: {path}")
    template = tools / "templates/interface.c.in"
    if "@PREPARE_HEADER@" not in template.read_text():
        raise ValueError(f"Incompatible Development template: {template}")
    header = root / api.name
    (root / "media").mkdir()
    (root / "media/visibility.h").write_text("#define MEDIA_PUBLIC\n")
    original = api.read_text()
    command = [
        sys.executable, tool, "--clang", shutil.which("clang-14") or "clang",
        f"--flag=-I{root}", "--api", header, "--include", package / "include", "--history", frozen,
        "--output", root, "--package", "Media", "--role", "Calculator",
        "--major", "2", "--minor", "2", "--index", "1", "--slots", "6",
        "--id", "com.example.media.Calculator", "--since", "0,1,2", "--shared",
        "--errors", "11", "10", "15", "14", "13", "16", "--versions", "0", "1", "2",
    ]

    def check(args, body, error=None):
        header.write_text(body)
        run = subprocess.run(args, capture_output=True, text=True, timeout=12)
        if run.returncode != int(bool(error)) or (error and error not in run.stderr):
            raise AssertionError(run.stderr or f"Unexpectedly accepted {error}")

    check(command, original)
    history = root / "approved.json"
    local = [history if item == frozen else item for item in command]
    approved = json.loads(frozen.read_text())
    for key in approved:
        incomplete = approved.copy()
        del incomplete[key]
        history.write_text(json.dumps(incomplete))
        check(local, original, "fields: expected")
    for key, value in (("shared", 1), ("major", True), ("errors", [1]),
                       ("versions", [0, 0, 2]), ("methods", [["bad"]])):
        history.write_text(json.dumps(dict(approved, **{key: value})))
        check(local + ["--review"], original, f"{key}")
    history.write_text('{"id": "old", "id": "new"}')
    check(local, original, "duplicate field id")
    history.unlink()
    check(local, original, "missing ABI record")
    check(local + ["--review"], original)
    check(command, "/// Reviewed contract.\n" + original)
    check(command, original.replace("typedef struct ", "typedef struct __attribute__((packed)) "),
          "natural alignment")
    swapped = original.replace("(*add)", "(*temp)").replace("(*sub)", "(*add)")
    swapped = swapped.replace("(*temp)", "(*sub)")
    check(command, swapped, "ABI mismatch")
    del approved["methods"]
    history.write_text(json.dumps(approved))
    check(local, swapped, "fields: expected")
    check(local + ["--review"], swapped, "fields: expected")
    check(command, original.replace("int32_t a", "uint32_t a"), "ABI mismatch")
    for key, value in [("--index", "2"), ("--slots", "5"), ("--since", "0,0,2"),
                       ("--id", "changed.Calculator")]:
        mutated = command.copy()
        mutated[mutated.index(key) + 1] = value
        check(mutated, original, "ABI mismatch")
    check([arg for arg in command if arg != "--shared"], original, "ABI mismatch")
    missing = original.replace(next(s for s in original.splitlines() if "(*mul)" in s), "")
    check(["0,1" if arg == "0,1,2" else arg for arg in command], missing, "ABI mismatch")
    # A new sparse minor can append methods in a review build only.
    added = original.replace("}", "  int32_t (*extra)(void *, int64_t *);\n}")
    sparse = command + ["100000"]
    sparse[sparse.index("--minor") + 1] = "100000"
    sparse[sparse.index("--since") + 1] = "0,1,2,100000"
    check(sparse, added, "ABI mismatch")
    check(sparse + ["--review"], added)
    if {p.name for p in root.iterdir() if p.name.isnumeric()} != {"0", "1", "2", "100000"}:
        raise AssertionError("Unexpected adapter for an unpublished minor")


if __name__ == "__main__":
    base = Path(__file__).resolve().parents[3]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--examples", type=Path, default=base / "examples/plugin")
    tools = base / "tools" if base.name == "plugin" and base.parent.name == "share" else base / "tools/plugin"
    parser.add_argument("--tools", type=Path, default=tools)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        verify(Path(directory), args.examples.resolve(), args.tools.resolve())
