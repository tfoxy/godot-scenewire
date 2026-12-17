#!/usr/bin/env python3
"""Select the Windows bundle artifact for the current workflow run."""

import os
from pathlib import Path
import subprocess
import sys
import time


WAIT_SECONDS = 3600
POLL_SECONDS = 10
REQUEST_SECONDS = 30
EARLY = 'wbundle-early'
FINAL = 'wbundle'


def query(run, path, jq, deadline):
    remaining = deadline - time.monotonic()
    if remaining <= 0:
        return None
    command = ['gh', 'api', '--paginate', f'{run}/{path}', '--jq', jq]
    try:
        return subprocess.check_output(command, timeout=min(REQUEST_SECONDS, remaining),
                                       encoding='utf-8').splitlines()
    except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as exc:
        print(f'Windows bundle API request failed: {exc}', file=sys.stderr, flush=True)
        return None


def wait_for_bundle(run):
    deadline = time.monotonic() + WAIT_SECONDS
    while time.monotonic() < deadline:
        # The producer's display name is "windows". Read its state first so the
        # artifact list can include uploads it finished before completing.
        conclusions = query(run, 'jobs',
                            '.jobs[] | select(.name == "windows" and .status == "completed") | .conclusion',
                            deadline)
        artifacts = query(run, 'artifacts',
                          '.artifacts[] | select(.expired == false and '
                          '(.name == "wbundle-early" or .name == "wbundle")) | .name', deadline)
        if artifacts is not None:
            # An uploaded early artifact is usable while the producer validates its row.
            if EARLY in artifacts:
                return EARLY
            if conclusions:
                # The final bundle is uploaded even when a later producer check fails.
                if FINAL in artifacts:
                    return FINAL
                raise RuntimeError(f'Windows bundle producer finished with {conclusions[0]} '
                                   'without wbundle-early or wbundle')

        remaining = deadline - time.monotonic()
        if remaining > 0:
            time.sleep(min(POLL_SECONDS, remaining))
    raise RuntimeError('Timed out after 60 minutes waiting for wbundle-early or wbundle')


def main():
    run = f"repos/{os.environ['GITHUB_REPOSITORY']}/actions/runs/{os.environ['GITHUB_RUN_ID']}"
    start = time.monotonic()
    try:
        artifact = wait_for_bundle(run)
        with Path(os.environ['GITHUB_OUTPUT']).open('a', encoding='utf-8') as stream:
            stream.write(f'artifact={artifact}\n')
        print(f'Selected Windows bundle artifact {artifact}')
    except (OSError, RuntimeError) as exc:
        print(f'::error::{exc}', file=sys.stderr)
        return 1
    finally:
        print(f'windows-bundle-wait: s={time.monotonic() - start:.0f}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
