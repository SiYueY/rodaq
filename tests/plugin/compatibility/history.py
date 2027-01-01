"""Compare the working records to a separate Git revision before accepting additions."""
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/plugin"))
from contract import compare_records, read_record


def verify(base):
    paths = subprocess.check_output(
        ["git", "ls-tree", "-r", "--name-only", base, "examples/plugin"], text=True)
    previous = {path for path in map(Path, paths.splitlines())
                if path.parent.name == "abi" and path.suffix == ".json"}
    current = set(Path("examples/plugin").glob("*/interface/abi/*.json"))
    for path in sorted(previous | current):
        if path not in current:
            raise ValueError(f"Missing approved ABI record: {path}")
        candidate = read_record(path.read_text(), path)
        if path in previous:
            origin = f"{base}:{path}"
            baseline = read_record(subprocess.check_output(["git", "show", origin]), origin)
            compare_records(baseline, candidate, allow_append=True)
    print(f"Compared {len(previous)} historical records, {len(current - previous)} new records")


if __name__ == "__main__":
    verify(sys.argv[1])
