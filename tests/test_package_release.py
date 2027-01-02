"""Exercise the release ZIP contract without loading any DLL or creating a tag."""
import hashlib
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
import warnings
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import package_release as release


TAG = "v0.0.0-rc.1"


def fixture(stamp):
    # Minimal bytes understood by check_dll. This file is never executable.
    data = bytearray(128)
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 0x3C, 64)
    struct.pack_into("<4sH16xH", data, 64, b"PE\0\0", 0x8664, 0x2000)
    return bytes(data) + stamp.encode("ascii") + b"\0"


class PackageTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        folder = Path(temp.name)
        # Keep the actual reference documents in scope. Redirect only dist/.
        destination = patch.object(release, "package_dir", return_value=str(folder))
        destination.start()
        self.addCleanup(destination.stop)
        for name in ("dxgi.dll", "banana.nvngx.dll", "nvngx_dlssnr.dll", "nrprobe.exe"):
            (folder / name).write_bytes(fixture(TAG))
        with patch.object(release, "git", side_effect=[TAG, "1700000000"]):
            self.files = dict(release.package(TAG, folder))
        self.zip = folder / release.zip_name(TAG)
        self.sums = folder / "SHA256SUMS.txt"

    def rewrite(self, files):
        with zipfile.ZipFile(self.zip, "w") as z:
            for name, data in files.items():
                z.writestr(f"Banana-Zero-{TAG}/{name}", data)
        self.sums.write_text("".join(f"{hashlib.sha256(data).hexdigest()}  {name}\n"
                                     for name, data in files.items()), encoding="utf-8")

    def test_only_plugin_and_reference_files(self):
        self.assertEqual(set(self.files), {"dxgi.dll"} | set(release.CONTENTS))
        self.assertEqual([name for name in self.files if name.endswith(".dll")], ["dxgi.dll"])
        self.assertEqual(self.files["dxgi.dll"], fixture(TAG))

    def test_matching_manifest_cannot_authorize_extra_files(self):
        for name in ("banana.nvngx.dll", "nvngx_dlssnr.dll", "../extra.txt", "dxgi.pdb"):
            with self.subTest(name=name):
                self.rewrite({**self.files, name: b"unexpected"})
                with self.assertRaisesRegex(release.Failed, "unexpected package manifest"):
                    release.verify(TAG)

    def test_duplicate_plugin(self):
        with warnings.catch_warnings(), zipfile.ZipFile(self.zip, "a") as z:
            warnings.simplefilter("ignore", UserWarning)
            z.writestr(f"Banana-Zero-{TAG}/dxgi.dll", self.files["dxgi.dll"])
        with self.assertRaisesRegex(release.Failed, "duplicate entry"):
            release.verify(TAG)

    def test_wrong_stamp_and_altered_document(self):
        for name, content, error in (("dxgi.dll", fixture(TAG + "-dirty"), "not stamped"),
                                     ("README.md", b"replacement", "repository copy")):
            with self.subTest(name=name):
                self.rewrite({**self.files, name: content})
                with self.assertRaisesRegex(release.Failed, error):
                    release.verify(TAG)


if __name__ == "__main__":
    unittest.main()
