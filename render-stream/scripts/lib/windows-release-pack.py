#!/usr/bin/env python3
"""Seal a staged Windows release (build-windows-release.sh) into its distributable zip.

Runs after code signing, when there is one, and never changes the staged files: it checks that
the stage holds exactly the release files, that every DLL passes w-version.py, and that the DLLs
are all Authenticode-signed (--signed) or all unsigned, then writes manifest.json and SHA256SUMS
beside them and zips the lot with fixed timestamps and order.

usage: windows-release-pack.py --stage DIR --out DIR --git-sha SHA [--signed]
prints the zip path; the zip is scenewire-windows-x86_64-<version>.zip
"""

import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import sys
import zipfile

SCRIPTS = Path(__file__).resolve().parents[1]
ROOT = SCRIPTS.parents[1]
DLLS = ("render_stream_capture.dll", "render_stream_net.dll", "grc_fmod.dll")
FILES = DLLS + ("render_stream_capture.gdextension", "LICENSE", "NOTICE", "THIRD_PARTY_LICENSES.txt",
                "build-info.txt")
GENERATED = ("manifest.json", "SHA256SUMS")
ZIP_TIME = (1980, 1, 1, 0, 0, 0)


def load_w_version():
    spec = importlib.util.spec_from_file_location("w_version", SCRIPTS / "w-version.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def authenticode(path):
    """True when the PE's certificate table (data directory 4) is present."""
    data = path.read_bytes()
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    opt = pe + 24
    if struct.unpack_from("<H", data, opt)[0] != 0x20B:
        raise SystemExit(f"windows-release-pack: {path.name} is not PE32+")
    n_dirs = struct.unpack_from("<I", data, opt + 108)[0]
    if n_dirs <= 4:
        return False
    offset, size = struct.unpack_from("<II", data, opt + 112 + 4 * 8)
    return bool(offset and size)


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--stage", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--git-sha", required=True)
    parser.add_argument("--signed", action="store_true",
                        help="require an Authenticode signature on every DLL (default: require none)")
    args = parser.parse_args(argv)
    stage = args.stage
    version = json.loads((ROOT / "package.json").read_text(encoding="utf-8"))["version"]

    # A previous pack's outputs are rewritten below.
    present = sorted(name for name in (p.relative_to(stage).as_posix() for p in stage.rglob("*")
                                       if p.is_file()) if name not in GENERATED)
    expected = sorted(FILES)
    if present != expected:
        raise SystemExit(f"windows-release-pack: stage {stage} holds {present}, expected {expected}")

    w_version = load_w_version()
    for name in DLLS:
        _, problems = w_version.check(stage / name, version)
        if problems:
            raise SystemExit(f"windows-release-pack: {name}: " + "; ".join(problems))
        if authenticode(stage / name) != args.signed:
            state = "unsigned" if args.signed else "already signed"
            raise SystemExit(f"windows-release-pack: {name} is {state}")

    manifest = dict(
        schema="scenewire-release-manifest/1", product="Scenewire", version=version,
        target="windows-x86_64", git_sha=args.git_sha, signed=args.signed,
        files=[dict(path=name, bytes=(stage / name).stat().st_size, sha256=sha256(stage / name))
               for name in sorted(FILES)])
    (stage / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    sums = sorted(FILES + ("manifest.json",))
    (stage / "SHA256SUMS").write_text("".join(f"{sha256(stage / n)}  {n}\n" for n in sums),
                                      encoding="utf-8")

    args.out.mkdir(parents=True, exist_ok=True)
    package = args.out / f"scenewire-windows-x86_64-{version}.zip"
    with zipfile.ZipFile(package, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for name in sorted(FILES + GENERATED):
            info = zipfile.ZipInfo(name, ZIP_TIME)
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            archive.writestr(info, (stage / name).read_bytes())
    print(f"windows-release-pack: {package} sha256 {sha256(package)} "
          f"({'signed' if args.signed else 'unsigned'}, {len(FILES) + len(GENERATED)} files)",
          file=sys.stderr)
    print(package)
    return 0


if __name__ == "__main__":
    sys.exit(main())
