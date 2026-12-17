#!/usr/bin/env python3
"""Write or verify the SHA-256 manifest for a Windows validation bundle."""

import argparse
import hashlib
import json
from pathlib import Path
import sys


MANIFEST = 'wbundle-digest.json'
EXCLUDED_FILES = {
    MANIFEST,  # The early artifact carries its own digest manifest.
    # Diagnostic output from w1-bundle.py, wfile-bundle.py, wlive-bundle.py and wswap-bundle.py.
    'w1/import.log',
    'wfile/gate0-import.log',
    'wfile/gate1-import.log',
    'wfile/gate2-import.log',
    'wfile/gate8-tex-import.log',
    'wlive/import.log',
    'wlive/core-build.log',
    'wswap/import.log',
    # The fixture imports regenerate these editor indexes with directory timestamps.
    # Runtime import data, including the converted textures, is still hashed.
    'w1/spike-import/editor/filesystem_cache10',
    'wfile/imports/gate0/editor/filesystem_cache10',
    'wfile/imports/gate1/editor/filesystem_cache10',
    'wfile/imports/gate2/editor/filesystem_cache10',
    'wfile/imports/gate8-tex/editor/filesystem_cache10',
    'wlive/imports/tag-scene/editor/filesystem_cache10',
    'wswap/imports/capture-scale/editor/filesystem_cache10',
}


def digests(bundle):
    files = {}
    for path in sorted(bundle.rglob('*')):
        relative = path.relative_to(bundle).as_posix()
        if relative not in EXCLUDED_FILES and path.is_file():
            with path.open('rb') as stream:
                files[relative] = hashlib.file_digest(stream, 'sha256').hexdigest()
    if not files:
        raise ValueError(f'bundle has no files: {bundle}')
    return files


def record_failure(path):
    if not path.exists():
        return  # The merge already treats an absent producer row as a failure.
    summary = json.loads(path.read_text(encoding='utf-8'))
    for row in summary['runs']:
        if row['id'] == 'windows':
            if row['rc'] == '0':
                row['rc'] = '1'
            if 'wbundle-digest' not in row['failing']:
                row['failing'].append('wbundle-digest')
    summary['failed'] = sum(row['rc'] != '0' for row in summary['runs'])
    path.write_text(json.dumps(summary, indent=2) + '\n', encoding='utf-8')


def check(bundle, manifest):
    expected = json.loads(manifest.read_text(encoding='utf-8'))
    if not isinstance(expected, dict) or not expected:
        raise ValueError(f'invalid digest manifest: {manifest}')
    actual = digests(bundle)
    for path in sorted(expected.keys() | actual.keys()):
        if path not in actual:
            print(f'wbundle-digest: missing: {path}', file=sys.stderr)
        elif path not in expected:
            print(f'wbundle-digest: added: {path}', file=sys.stderr)
        elif expected[path] != actual[path]:
            print(f'wbundle-digest: changed: {path}', file=sys.stderr)
    if expected != actual:
        return 1
    print(f'wbundle-digest: verified {len(actual)} files')
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    write = commands.add_parser('write', help='write a manifest into the bundle')
    write.add_argument('bundle', type=Path)
    verify = commands.add_parser('check', help='compare a bundle to a saved manifest')
    verify.add_argument('bundle', type=Path)
    verify.add_argument('manifest', type=Path)
    verify.add_argument('--validation-summary', type=Path, help='mark the Windows verdict on failure')
    args = parser.parse_args()

    try:
        if args.command == 'write':
            files = digests(args.bundle)
            (args.bundle / MANIFEST).write_text(json.dumps(files, indent=2) + '\n', encoding='utf-8')
            print(f'wbundle-digest: recorded {len(files)} files')
            return 0
        rc = check(args.bundle, args.manifest)
    except (OSError, ValueError) as exc:
        print(f'wbundle-digest: {exc}', file=sys.stderr)
        rc = 1
    if rc and args.command == 'check' and args.validation_summary is not None:
        record_failure(args.validation_summary)
    return rc


if __name__ == '__main__':
    sys.exit(main())
