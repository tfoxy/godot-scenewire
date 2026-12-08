#!/usr/bin/env python3
"""Check the version resource of Scenewire's Windows DLLs, without dependencies.

Every shipped DLL must carry a VERSIONINFO resource whose ProductName is "Scenewire" and whose
ProductVersion and FileVersion (strings and the numeric fixed info) equal the repository's
package.json version, so all files of one release agree. OriginalFilename must name the file
itself and InternalName its stem; CompanyName must name the copyright holder (which also catches
a resource compiled with the wrong input code page), and FileDescription and LegalCopyright must
be set.
Code signing requires this metadata, and signing comes after this check, so the checked bytes
must be the shipped bytes: run it on the final files, after any stripping.

usage: w-version.py [--package-json FILE | --version X.Y.Z] [--json OUT] DLL...
"""

import argparse
import json
from pathlib import Path
import re
import struct
import sys


PRODUCT_NAME = "Scenewire"
COMPANY_NAME = "Tom\u00e1s Fox"  # the LICENSE copyright holder
RT_VERSION = 16
REQUIRED_STRINGS = ("FileDescription", "LegalCopyright")
VERSION_RE = re.compile(r"^(\d+)\.(\d+)\.(\d+)(?:[-+][0-9A-Za-z.+-]+)?$")


class VersionError(ValueError):
    pass


class PE:
    """Just enough of a PE32+ image to read its resource directory."""

    def __init__(self, data):
        self.data = data
        if self.take(0, 2) != b"MZ":
            raise VersionError("not a PE: missing MZ signature")
        pe = self.unpack("<I", 0x3C)[0]
        if self.take(pe, 4) != b"PE\0\0":
            raise VersionError("not a PE: missing PE signature")
        sections, = self.unpack("<H", pe + 6)
        optional_size, = self.unpack("<H", pe + 20)
        opt = pe + 24
        magic, = self.unpack("<H", opt)
        if magic != 0x20B or optional_size < 112:
            raise VersionError("not PE32+: optional header magic must be 0x20b")
        n_dirs, = self.unpack("<I", opt + 108)
        self.resource = self.unpack("<II", opt + 112 + 2 * 8) if n_dirs > 2 else (0, 0)
        self.sections = []
        for i in range(sections):
            header = opt + optional_size + i * 40
            virtual_size, rva, raw_size, raw_offset = self.unpack("<IIII", header + 8)
            self.sections.append((rva, max(virtual_size, raw_size), raw_offset, raw_size))

    def take(self, offset, size):
        if offset < 0 or size < 0 or offset + size > len(self.data):
            raise VersionError(f"truncated PE at file offset 0x{offset:x}")
        return self.data[offset:offset + size]

    def unpack(self, fmt, offset):
        return struct.unpack(fmt, self.take(offset, struct.calcsize(fmt)))

    def offset(self, rva, size):
        for start, span, raw_offset, raw_size in self.sections:
            if start <= rva and rva + size <= start + min(span, raw_size):
                return raw_offset + rva - start
        raise VersionError(f"RVA 0x{rva:x} (+{size}) is outside every section's raw data")

    def version_resources(self):
        """The raw bytes of every RT_VERSION resource (any name, any language)."""
        rva, size = self.resource
        if not rva or not size:
            return []
        base = self.offset(rva, 16)
        found = []

        def entries(table):
            named, ids = self.unpack("<HH", base + table + 12)
            for i in range(named + ids):
                yield self.unpack("<II", base + table + 16 + i * 8)

        def leaves(target, depth):
            if depth > 3:
                raise VersionError("resource directory is deeper than type/name/language")
            if target & 0x80000000:
                for _, child in entries(target & 0x7FFFFFFF):
                    leaves(child, depth + 1)
                return
            data_rva, data_size = self.unpack("<II", base + target)
            found.append(self.take(self.offset(data_rva, data_size), data_size))

        for ident, target in entries(0):
            if not ident & 0x80000000 and ident == RT_VERSION:
                leaves(target, 1)
        return found


def read_block(data, offset):
    """One VS_VERSIONINFO-style node: (key, value bytes, value type, children, end)."""
    if offset + 6 > len(data):
        raise VersionError("truncated version block header")
    length, value_length, value_type = struct.unpack_from("<HHH", data, offset)
    end = offset + length
    if length < 6 or end > len(data):
        raise VersionError(f"version block at {offset} has a bad length {length}")
    cursor = offset + 6
    key_end = cursor
    while key_end + 1 < end and data[key_end:key_end + 2] != b"\0\0":
        key_end += 2
    key = data[cursor:key_end].decode("utf-16-le")
    cursor = (key_end + 2 + 3) & ~3
    # Text values count UTF-16 code units; binary values count bytes.
    value_bytes = value_length * 2 if value_type == 1 else value_length
    value = data[cursor:min(cursor + value_bytes, end)]
    cursor = (cursor + value_bytes + 3) & ~3
    children = []
    while cursor < end:
        child = read_block(data, cursor)
        children.append(child)
        cursor = (child[4] + 3) & ~3
    return key, value, value_type, children, end


def parse_version_info(raw):
    key, value, _, children, _ = read_block(raw, 0)
    if key != "VS_VERSION_INFO":
        raise VersionError(f"root key is {key!r}, not VS_VERSION_INFO")
    if len(value) < 52 or struct.unpack_from("<I", value, 0)[0] != 0xFEEF04BD:
        raise VersionError("missing VS_FIXEDFILEINFO")
    file_ms, file_ls, product_ms, product_ls = struct.unpack_from("<IIII", value, 8)

    def quad(ms, ls):
        return f"{ms >> 16}.{ms & 0xFFFF}.{ls >> 16}.{ls & 0xFFFF}"

    strings = {}
    for child_key, _, _, tables, _ in children:
        if child_key != "StringFileInfo":
            continue
        for _, _, _, entries, _ in tables:
            for name, text, _, _, _ in entries:
                strings[name] = text.decode("utf-16-le").rstrip("\0")
    return dict(fixed_file_version=quad(file_ms, file_ls),
                fixed_product_version=quad(product_ms, product_ls), strings=strings)


def expected_quad(version):
    match = VERSION_RE.match(version)
    if not match or any(int(part) > 65535 for part in match.groups()):
        raise VersionError(f"version {version!r} is not MAJOR.MINOR.PATCH[-pre][+build]")
    return ".".join(match.groups()) + ".0"


def check(path, version):
    """The parsed resource of one file and a list of problems (empty when it passes)."""
    path = Path(path)
    resources = PE(path.read_bytes()).version_resources()
    if not resources:
        return None, ["no VERSIONINFO resource"]
    if len(resources) > 1:
        return None, [f"{len(resources)} VERSIONINFO resources; expected one"]
    info = parse_version_info(resources[0])
    strings = info["strings"]
    problems = []
    want = {"ProductName": PRODUCT_NAME, "CompanyName": COMPANY_NAME, "ProductVersion": version,
            "FileVersion": version, "OriginalFilename": path.name, "InternalName": path.name.rsplit(".", 1)[0]}
    for name, value in want.items():
        if strings.get(name) != value:
            problems.append(f"{name} is {strings.get(name)!r}, expected {value!r}")
    for name in REQUIRED_STRINGS:
        if not strings.get(name):
            problems.append(f"{name} is empty or missing")
    quad = expected_quad(version)
    for field in ("fixed_file_version", "fixed_product_version"):
        if info[field] != quad:
            problems.append(f"{field} is {info[field]}, expected {quad}")
    return info, problems


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--package-json", type=Path,
                        default=Path(__file__).resolve().parents[2] / "package.json")
    source.add_argument("--version")
    parser.add_argument("--json", type=Path, help="write the parsed resources here")
    parser.add_argument("files", nargs="+", type=Path)
    args = parser.parse_args(argv)
    version = args.version or json.loads(args.package_json.read_text(encoding="utf-8"))["version"]
    try:
        expected_quad(version)
    except VersionError as error:
        print(f"w-version: {error}", file=sys.stderr)
        return 2
    report = dict(schema="render-stream-w-version/1", version=version, files=[])
    failed = 0
    for path in args.files:
        try:
            info, problems = check(path, version)
        except (OSError, VersionError) as error:
            info, problems = None, [str(error)]
        report["files"].append(dict(path=str(path), ok=not problems, problems=problems,
                                    resource=info))
        if problems:
            failed += 1
            for problem in problems:
                print(f"FAIL w-version {path}: {problem}")
        else:
            s = info["strings"]
            print(f"PASS w-version {path}: {s['ProductName']} {s['ProductVersion']} "
                  f"({s['FileDescription']})")
    if args.json:
        args.json.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
