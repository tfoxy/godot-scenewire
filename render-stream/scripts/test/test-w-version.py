#!/usr/bin/env python3
"""w-version.py on synthetic PE32+ DLLs: a complete resource passes, and a DLL without one, or
with the wrong product name, version or file name, is refused."""
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
TOOL = HERE.parent / "w-version.py"
spec = importlib.util.spec_from_file_location("w_version", TOOL)
w_version = importlib.util.module_from_spec(spec)
spec.loader.exec_module(w_version)

VERSION = "1.2.3"
NAME = "render_stream_capture.dll"


def pad4(data):
    return data + b"\0" * (-len(data) % 4)


def block(key, value=b"", value_type=0, children=(), value_units=None):
    """One VS_VERSIONINFO node, laid out as the resource compiler writes it."""
    head = pad4(struct.pack("<HHH", 0, 0, 0) + (key + "\0").encode("utf-16-le"))
    body = pad4(head + value)
    for child in children:
        body = pad4(body) + child
    units = value_units if value_units is not None else len(value)
    return struct.pack("<HHH", len(body), units, value_type) + body[6:]


def text(key, value):
    encoded = (value + "\0").encode("utf-16-le")
    return block(key, encoded, 1, value_units=len(encoded) // 2)


def version_info(strings, quad=(1, 2, 3, 0)):
    ms = (quad[0] << 16) | quad[1]
    ls = (quad[2] << 16) | quad[3]
    fixed = struct.pack("<13I", 0xFEEF04BD, 0x10000, ms, ls, ms, ls, 0x3F, 0, 0x40004, 2, 0, 0, 0)
    table = block("040904b0", value_type=1, children=[text(k, v) for k, v in strings.items()])
    translation = block("Translation", struct.pack("<HH", 0x409, 1200))
    return block("VS_VERSION_INFO", fixed, 0, [
        block("StringFileInfo", value_type=1, children=[table]),
        block("VarFileInfo", value_type=1, children=[translation]),
    ])


def rsrc(payload, rva):
    """A type/name/language resource tree with one RT_VERSION leaf, as section bytes."""
    def directory(ident, target):
        return struct.pack("<IIHHHH", 0, 0, 0, 0, 0, 1) + struct.pack("<II", ident, target)

    tree = (directory(16, 0x80000000 | 24) + directory(1, 0x80000000 | 48) +
            directory(0x409, 72) + struct.pack("<IIII", rva + 88, len(payload), 0, 0))
    return tree + payload


def pe(payload=None):
    """A minimal PE32+ DLL whose only section is .rsrc (or a blank .text without a resource)."""
    data = bytearray(0x400)
    opt = 0x98
    data[0:2] = b"MZ"
    struct.pack_into("<I", data, 0x3C, 0x80)
    data[0x80:0x84] = b"PE\0\0"
    struct.pack_into("<HHIIIHH", data, 0x84, 0x8664, 1, 0, 0, 0, 240, 0x2022)
    struct.pack_into("<H", data, opt, 0x20B)
    struct.pack_into("<I", data, opt + 60, 0x200)
    struct.pack_into("<I", data, opt + 108, 16)
    section = rsrc(payload, 0x1000) if payload is not None else b"\0" * 16
    section = section + b"\0" * (-len(section) % 0x200)
    if payload is not None:
        struct.pack_into("<II", data, opt + 112 + 2 * 8, 0x1000, len(section))
    header = opt + 240
    data[header:header + 8] = (b".rsrc" if payload is not None else b".text").ljust(8, b"\0")
    struct.pack_into("<IIII", data, header + 8, len(section), 0x1000, len(section), 0x400)
    return bytes(data) + section


def strings(**overrides):
    values = {
        "CompanyName": "Tomás Fox",
        "FileDescription": "Scenewire capture GDExtension",
        "FileVersion": VERSION,
        "InternalName": "render_stream_capture",
        "LegalCopyright": "Copyright (c) 2026 Tomás Fox. Apache License 2.0.",
        "OriginalFilename": NAME,
        "ProductName": "Scenewire",
        "ProductVersion": VERSION,
    }
    values.update(overrides)
    return {k: v for k, v in values.items() if v is not None}


class WVersion(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="w-version-")
        self.dir = Path(self.temporary.name)

    def tearDown(self):
        self.temporary.cleanup()

    def dll(self, data, name=NAME, subdir=""):
        path = self.dir / subdir / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return path

    def run_tool(self, *args):
        return subprocess.run([sys.executable, "-I", str(TOOL), "--version", VERSION, *map(str, args)],
                              capture_output=True, text=True, timeout=30)

    def problems(self, data, name=NAME):
        return w_version.check(self.dll(data, name), VERSION)[1]

    def test_complete_resource_passes(self):
        path = self.dll(pe(version_info(strings())))
        report = self.dir / "report.json"
        result = self.run_tool("--json", report, path)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("PASS w-version", result.stdout)
        entry = json.loads(report.read_text(encoding="utf-8"))["files"][0]
        self.assertTrue(entry["ok"])
        self.assertEqual(entry["resource"]["strings"]["CompanyName"], "Tomás Fox")
        self.assertEqual(entry["resource"]["fixed_product_version"], "1.2.3.0")

    def test_dll_without_resource_is_refused(self):
        good = self.dll(pe(version_info(strings())), subdir="good")
        bare = self.dll(pe(None), subdir="bare")
        result = self.run_tool(good, bare)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn(f"FAIL w-version {bare}: no VERSIONINFO resource", result.stdout)
        self.assertIn(f"PASS w-version {good}", result.stdout)

    def test_wrong_product_name_is_refused(self):
        self.assertEqual(self.problems(pe(version_info(strings(ProductName="Other")))),
                         ["ProductName is 'Other', expected 'Scenewire'"])

    def test_product_version_differing_from_package_is_refused(self):
        problems = self.problems(pe(version_info(strings(ProductVersion="1.2.4"))))
        self.assertEqual(problems, ["ProductVersion is '1.2.4', expected '1.2.3'"])

    def test_fixed_version_differing_from_package_is_refused(self):
        problems = self.problems(pe(version_info(strings(), quad=(1, 2, 4, 0))))
        self.assertEqual(problems, ["fixed_file_version is 1.2.4.0, expected 1.2.3.0",
                                    "fixed_product_version is 1.2.4.0, expected 1.2.3.0"])

    def test_renamed_file_is_refused(self):
        problems = self.problems(pe(version_info(strings())), name="renamed.dll")
        self.assertEqual(problems, [f"OriginalFilename is '{NAME}', expected 'renamed.dll'",
                                    "InternalName is 'render_stream_capture', expected 'renamed'"])

    def test_mis_encoded_company_name_is_refused(self):
        problems = self.problems(pe(version_info(strings(CompanyName="TomÃ¡s Fox"))))
        self.assertEqual(len(problems), 1)
        self.assertTrue(problems[0].startswith("CompanyName is"), problems)

    def test_missing_description_is_refused(self):
        self.assertEqual(self.problems(pe(version_info(strings(FileDescription=None)))),
                         ["FileDescription is empty or missing"])

    def test_not_a_pe_is_refused(self):
        result = self.run_tool(self.dll(b"not a dll"))
        self.assertEqual(result.returncode, 1)
        self.assertIn("missing MZ signature", result.stdout)

    def test_package_json_is_the_default_version_source(self):
        package = json.loads((HERE.parents[2] / "package.json").read_text(encoding="utf-8"))["version"]
        quad = tuple(int(part) for part in w_version.expected_quad(package).split("."))
        current = self.dll(pe(version_info(strings(ProductVersion=package, FileVersion=package), quad)),
                           subdir="current")
        result = subprocess.run([sys.executable, "-I", str(TOOL), str(current)],
                                capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        if package != VERSION:
            stale = self.dll(pe(version_info(strings())), subdir="stale")
            result = subprocess.run([sys.executable, "-I", str(TOOL), str(stale)],
                                    capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn(f"ProductVersion is '{VERSION}', expected '{package}'", result.stdout)

    def test_bad_version_argument_is_a_usage_error(self):
        result = subprocess.run([sys.executable, "-I", str(TOOL), "--version", "1.2",
                                 str(self.dll(pe(None)))], capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 2)


if __name__ == "__main__":
    unittest.main()
