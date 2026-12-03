#!/usr/bin/env python3
"""Fetch the digest-pinned Linux amd64 Perfetto traceconv used for host analysis."""

import argparse
import hashlib
import os
from pathlib import Path
import shutil
import sys
import tempfile
import urllib.request
import zipfile


VERSION = "v59.1"
URL = f"https://github.com/google/perfetto/releases/download/{VERSION}/linux-amd64.zip"
EXPECTED_ZIP_SHA256 = "7deb8c2572c6ae7ec80cd719d388041079827b0c44a1659694d5d88faa4f501e"
EXPECTED_EXE_SHA256 = "60d8f21da530f49541ac60097a9bab216ae1f502359143909e0e58b0dfc7b602"
INSTALL = Path(__file__).resolve().parents[2] / ".local/tools/perfetto" / VERSION


def verify(path, expected):
    with path.open("rb") as stream:
        observed = hashlib.file_digest(stream, "sha256").hexdigest()
    if observed != expected:
        raise ValueError(f"{path}: sha256 mismatch: expected {expected}, got {observed}")


def fetch(out=INSTALL):
    exe = out / "traceconv"
    if exe.exists():
        verify(exe, EXPECTED_EXE_SHA256)
        if not (out / "LICENSE").is_file():
            raise ValueError(f"{out}: verified traceconv is missing its LICENSE")
        exe.chmod(exe.stat().st_mode | 0o111)
        return exe
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".traceconv-", dir=out.parent) as staging:
        stage = Path(staging)
        archive_path = stage / "linux-amd64.zip"
        with urllib.request.urlopen(URL, timeout=60) as response, archive_path.open("wb") as dest:
            shutil.copyfileobj(response, dest)
        verify(archive_path, EXPECTED_ZIP_SHA256)
        with zipfile.ZipFile(archive_path) as archive:
            # Never unpack unrelated executables or archive-controlled paths.
            for name in ("traceconv", "LICENSE"):
                with archive.open(f"linux-amd64/{name}") as source, (stage / name).open("wb") as dest:
                    shutil.copyfileobj(source, dest)
        verify(stage / "traceconv", EXPECTED_EXE_SHA256)
        (stage / "traceconv").chmod(0o755)
        out.mkdir(parents=True, exist_ok=True)
        os.replace(stage / "LICENSE", out / "LICENSE")
        os.replace(stage / "traceconv", exe)
    return exe


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--print-path", action="store_true", help="print the install path without fetching")
    args = parser.parse_args()
    try:
        print(INSTALL / "traceconv" if args.print_path else fetch())
    except (OSError, ValueError, KeyError, zipfile.BadZipFile) as exc:
        print(f"fetch-traceconv: {URL}: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
