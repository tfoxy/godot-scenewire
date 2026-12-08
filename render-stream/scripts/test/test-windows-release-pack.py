#!/usr/bin/env python3
"""windows-release-pack.py on a synthetic stage: it packs exactly the release files with their
checksums and manifest, reproducibly, and refuses an incomplete stage (one without the
third-party licences, for one), an extra file, a DLL that fails the version check, and a signing
state other than the one requested. Also build-windows-release.sh's --out guard: an explicit
directory that is not empty is refused before anything is built."""
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile

HERE = Path(__file__).resolve().parent
TOOL = HERE.parent / "lib/windows-release-pack.py"
VERSION = json.loads((HERE.parents[2] / "package.json").read_text(encoding="utf-8"))["version"]
DESCRIPTIONS = {
    "render_stream_capture.dll": "Scenewire capture GDExtension",
    "render_stream_net.dll": "Scenewire network module",
    "grc_fmod.dll": "Scenewire FMOD audio host module",
}

spec = importlib.util.spec_from_file_location("test_w_version", HERE / "test-w-version.py")
builder = importlib.util.module_from_spec(spec)
spec.loader.exec_module(builder)


def dll(name, signed=False, **overrides):
    strings = builder.strings(FileDescription=DESCRIPTIONS[name], FileVersion=VERSION,
                              ProductVersion=VERSION, OriginalFilename=name,
                              InternalName=name.rsplit(".", 1)[0])
    strings.update(overrides)
    quad = tuple(int(part) for part in VERSION.split("-")[0].split("+")[0].split(".")) + (0,)
    data = bytearray(builder.pe(builder.version_info(strings, quad)))
    if signed:
        # A certificate table entry (data directory 4); its contents are not inspected.
        struct.pack_into("<II", data, 0x98 + 112 + 4 * 8, len(data), 8)
        data += b"\0" * 8
    return bytes(data)


class Pack(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="windows-release-pack-")
        self.dir = Path(self.temporary.name)
        self.stage = self.dir / "stage"
        self.stage.mkdir()
        for name in DESCRIPTIONS:
            (self.stage / name).write_bytes(dll(name))
        (self.stage / "render_stream_capture.gdextension").write_text(
            '[libraries]\nwindows.x86_64 = "render_stream_capture.dll"\n')
        for name in ("LICENSE", "NOTICE", "THIRD_PARTY_LICENSES.txt", "build-info.txt"):
            (self.stage / name).write_text(f"{name}\n")

    def tearDown(self):
        self.temporary.cleanup()

    def pack(self, *extra, out="out"):
        return subprocess.run([sys.executable, "-I", str(TOOL), "--stage", str(self.stage),
                               "--out", str(self.dir / out), "--git-sha", "0" * 40, *extra],
                              capture_output=True, text=True, timeout=30)

    def test_packs_release_files_with_checksums_and_manifest(self):
        result = self.pack()
        self.assertEqual(result.returncode, 0, result.stderr)
        package = Path(result.stdout.strip())
        self.assertEqual(package.name, f"scenewire-windows-x86_64-{VERSION}.zip")
        with zipfile.ZipFile(package) as archive:
            names = archive.namelist()
            files = {name: archive.read(name) for name in names}
        self.assertEqual(names, sorted([*DESCRIPTIONS, "render_stream_capture.gdextension", "LICENSE",
                                        "NOTICE", "THIRD_PARTY_LICENSES.txt", "build-info.txt",
                                        "manifest.json", "SHA256SUMS"]))
        manifest = json.loads(files["manifest.json"])
        self.assertEqual((manifest["product"], manifest["version"], manifest["signed"]),
                         ("Scenewire", VERSION, False))
        for entry in manifest["files"]:
            self.assertEqual(hashlib.sha256(files[entry["path"]]).hexdigest(), entry["sha256"])
        sums = dict(reversed(line.split("  ")) for line in files["SHA256SUMS"].decode().splitlines())
        self.assertEqual(set(sums), set(names) - {"SHA256SUMS"})
        for name, digest in sums.items():
            self.assertEqual(hashlib.sha256(files[name]).hexdigest(), digest)
        # Re-packing the same stage gives the same bytes.
        again = self.pack(out="again")
        self.assertEqual(again.returncode, 0, again.stderr)
        self.assertEqual(Path(again.stdout.strip()).read_bytes(), package.read_bytes())

    def test_signed_stage_needs_signed_flag(self):
        for name in DESCRIPTIONS:
            (self.stage / name).write_bytes(dll(name, signed=True))
        refused = self.pack()
        self.assertEqual(refused.returncode, 1)
        self.assertIn("is already signed", refused.stderr)
        result = self.pack("--signed")
        self.assertEqual(result.returncode, 0, result.stderr)
        with zipfile.ZipFile(result.stdout.strip()) as archive:
            self.assertTrue(json.loads(archive.read("manifest.json"))["signed"])

    def test_unsigned_dll_refused_when_signing_expected(self):
        (self.stage / "grc_fmod.dll").write_bytes(dll("grc_fmod.dll"))
        for name in ("render_stream_capture.dll", "render_stream_net.dll"):
            (self.stage / name).write_bytes(dll(name, signed=True))
        result = self.pack("--signed")
        self.assertEqual(result.returncode, 1)
        self.assertIn("grc_fmod.dll is unsigned", result.stderr)

    def test_missing_file_is_refused(self):
        (self.stage / "grc_fmod.dll").unlink()
        result = self.pack()
        self.assertEqual(result.returncode, 1)
        self.assertIn("expected", result.stderr)

    def test_stage_without_third_party_licences_is_refused(self):
        (self.stage / "THIRD_PARTY_LICENSES.txt").unlink()
        result = self.pack()
        self.assertEqual(result.returncode, 1)
        self.assertIn("THIRD_PARTY_LICENSES.txt", result.stderr)

    def test_extra_file_is_refused(self):
        (self.stage / "grc_fmod_smoke.exe").write_bytes(b"MZ")
        result = self.pack()
        self.assertEqual(result.returncode, 1)
        self.assertIn("grc_fmod_smoke.exe", result.stderr)

    def test_version_resource_mismatch_is_refused(self):
        (self.stage / "render_stream_net.dll").write_bytes(
            dll("render_stream_net.dll", ProductVersion="9.9.9"))
        result = self.pack()
        self.assertEqual(result.returncode, 1)
        self.assertIn("render_stream_net.dll: ProductVersion is '9.9.9'", result.stderr)



class StageOut(unittest.TestCase):
    """build-windows-release.sh's argument guard, on a copy whose toolchain step stops the run."""

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="windows-release-out-")
        self.dir = Path(self.temporary.name)
        scripts = self.dir / "render-stream/scripts"
        (scripts / "lib").mkdir(parents=True)
        self.script = scripts / "build-windows-release.sh"
        self.script.write_bytes((HERE.parent / "build-windows-release.sh").read_bytes())
        # Reaching the toolchain step means the arguments were accepted.
        (scripts / "lib/llvm-mingw.sh").write_text("llvm_mingw_ensure() { echo reached-build; exit 42; }\n")
        (scripts / "lib/quiet.sh").write_text('echo "quiet lock taken" >&2; exit 43\n')

    def tearDown(self):
        self.temporary.cleanup()

    def run_script(self, *args, wrapped=True):
        env = {"PATH": "/usr/bin:/bin", "HOME": str(self.dir)}
        if wrapped:
            env["RS_QUIET_BUILD_WRAPPED"] = "1"
        return subprocess.run(["bash", str(self.script), *map(str, args)], env=env,
                              capture_output=True, text=True, timeout=30)

    def test_non_empty_out_is_refused_before_building(self):
        out = self.dir / "mine"
        out.mkdir()
        (out / "keep.txt").write_text("caller data")
        for wrapped in (True, False):  # refused before the quiet lock, too
            result = self.run_script("--out", out, wrapped=wrapped)
            self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
            self.assertIn("not an empty directory", result.stderr)
            self.assertNotIn("reached-build", result.stdout)
            self.assertNotIn("quiet lock", result.stderr)
        self.assertEqual((out / "keep.txt").read_text(), "caller data")

    def test_file_out_is_refused(self):
        out = self.dir / "file"
        out.write_text("x")
        self.assertEqual(self.run_script("--out", out).returncode, 2)
        self.assertEqual(out.read_text(), "x")

    def test_absent_or_empty_out_is_accepted(self):
        empty = self.dir / "empty"
        empty.mkdir()
        for out in (self.dir / "absent", empty):
            result = self.run_script("--out", out)
            self.assertEqual(result.returncode, 42, result.stdout + result.stderr)
            self.assertIn("reached-build", result.stdout)

    def test_bad_arguments_are_a_usage_error(self):
        self.assertEqual(self.run_script("--out").returncode, 2)
        self.assertEqual(self.run_script("--bogus").returncode, 2)


if __name__ == "__main__":
    unittest.main()
