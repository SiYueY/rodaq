"""Small negative checks for the release verifier, without ROS or a build."""
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "tools/verify_release_package.py"
SPEC = importlib.util.spec_from_file_location("verify_release_package", SCRIPT)
verifier = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(verifier)


class ReleasePackageGuardTest(unittest.TestCase):
    def test_optimized_execution_rejected(self):
        result = subprocess.run([sys.executable, "-O", str(SCRIPT), "--help"],
                                capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("requires Python without optimization", result.stderr)

    def test_archive_entries_and_inventory(self):
        root = verifier.RELEASE_NAME
        for variant in ("valid", "traversal", "symlink", "hardlink", "duplicate",
                        "extra", "bad_hash", "missing", "outside"):
            with self.subTest(variant=variant), tempfile.TemporaryDirectory() as directory:
                base = Path(directory)
                archive = base / "release.tar.gz"
                dest = base / "extracted"
                dest.mkdir()
                with tarfile.open(archive, "w:gz") as tf:
                    info = tarfile.TarInfo(root)
                    info.type = tarfile.DIRTYPE
                    info.mode = 0o755
                    tf.addfile(info)

                    def add(name, payload):
                        entry = tarfile.TarInfo(name)
                        entry.size = len(payload)
                        tf.addfile(entry, io.BytesIO(payload))

                    content = b"valid"
                    digest = hashlib.sha256(content).hexdigest()
                    manifest = {"installed_file_sha256": {
                        "payload": "0" * 64 if variant == "bad_hash" else digest}}
                    add(root + "/RELEASE.json", json.dumps(manifest).encode())
                    if variant != "missing":
                        add(root + "/payload", content)
                    if variant == "traversal":
                        add(root + "/../escaped", b"bad")
                    if variant == "outside":
                        add("outside", b"bad")
                    if variant in ("symlink", "hardlink"):
                        info = tarfile.TarInfo(root + "/link")
                        info.type = tarfile.SYMTYPE if variant == "symlink" else tarfile.LNKTYPE
                        info.linkname = "../outside"
                        tf.addfile(info)
                    if variant == "duplicate":
                        add(root + "/payload", content)
                    if variant == "extra":
                        add(root + "/extra", b"bad")
                if variant == "valid":
                    verifier.extract_release(archive, dest)
                    self.assertEqual((dest / root / "payload").read_bytes(), content)
                else:
                    with self.assertRaises(RuntimeError):
                        verifier.extract_release(archive, dest)
                    self.assertFalse((dest / "escaped").exists())
                    self.assertFalse((dest / "outside").exists())


if __name__ == "__main__":
    unittest.main()
