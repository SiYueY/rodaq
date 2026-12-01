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
from unittest.mock import patch

SCRIPT = Path(__file__).resolve().parents[1] / "tools/verify_release_package.py"
SPEC = importlib.util.spec_from_file_location("verify_release_package", SCRIPT)
verifier = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(verifier)


class ReleasePackageGuardTest(unittest.TestCase):
    def test_release_names_follow_project_version(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "CMakeLists.txt"
            source.write_text("project(RoDAQ VERSION 2.13.4 LANGUAGES C CXX)\n")
            for ros in ("humble", "jazzy"):
                for arch in ("amd64", "arm64"):
                    self.assertEqual(verifier.project_release_name(ros, source, arch=arch),
                                     f"rodaq-2.13.4-linux-{arch}-{ros}")
            for invalid in ("1.2", "1.2.3.4", "01.2.3", "1.2.3-rc.1"):
                source.write_text(f"project(RoDAQ VERSION {invalid} LANGUAGES C CXX)\n")
                with self.assertRaises(RuntimeError):
                    verifier.project_release_name("humble", source)
        for ros in ("humble", "jazzy"):
            for arch in ("amd64", "arm64"):
                result = subprocess.check_output([sys.executable, str(SCRIPT), "--ros-distro",
                                                  ros, "--arch", arch, "--print-release-name"], text=True)
                self.assertEqual(result.strip(), verifier.project_release_name(ros, arch=arch))

    def test_native_architecture_and_elf_gate(self):
        for machine, arch in (("x86_64", "amd64"), ("aarch64", "arm64")):
            with patch.object(verifier.platform, "system", return_value="Linux"), patch.object(
                    verifier.platform, "machine", return_value=machine):
                self.assertEqual(verifier.native_architecture(), arch)
            header = f"  Class: ELF64\n  Machine: {verifier.ELF_MACHINES[arch]}\n"
            with patch.object(verifier, "run_checked", return_value=header):
                verifier.validate_elf_architecture(Path("probe"), arch, {})
                other = "arm64" if arch == "amd64" else "amd64"
                with self.assertRaises(RuntimeError):
                    verifier.validate_elf_architecture(Path("probe"), other, {})
        with patch.object(verifier.platform, "machine", return_value="riscv64"):
            with self.assertRaises(RuntimeError):
                verifier.native_architecture()

    def test_runtime_only_rejects_invalid_archive_names(self):
        for name in ("rodaq-1.2.3-linux-arm64-humble.tar.gz",
                     "rodaq-1.2.3-linux-amd64-jazzy.tar.gz",
                     "rodaq-1.2-linux-amd64-humble.tar.gz",
                     "rodaq-1.2.3-linux-amd64-humble",
                     "rodaq-1.2.3-linux-amd64-humble-attempt-1.tar.gz"):
            with self.subTest(name=name):
                result = subprocess.run([sys.executable, str(SCRIPT), "--runtime-only", name,
                                         "--ros-distro", "humble", "--arch", "amd64"], capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("Archive name must match", result.stderr)

    def test_optimized_execution_rejected(self):
        result = subprocess.run([sys.executable, "-O", str(SCRIPT), "--help"],
                                capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("requires Python without optimization", result.stderr)

    def test_archive_entries_and_inventory(self):
        root = verifier.RELEASE_NAME = verifier.project_release_name("humble")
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
