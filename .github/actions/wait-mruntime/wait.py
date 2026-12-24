#!/usr/bin/env python3
"""Wait for the macOS runtime bundle artifact of the current workflow run."""

import os
from pathlib import Path
import subprocess
import sys
import time


# The producer chain's own job limits: capture (120 min), then macos-bundle (30 min).
WAIT_SECONDS = (120 + 30) * 60
# Several jobs poll at once, and the run's token has one hourly request limit.
POLL_SECONDS = 30
REQUEST_SECONDS = 30
ARTIFACT = 'mruntime'
PRODUCER = 'macos-bundle'


def query(run, path, jq, deadline):
    remaining = deadline - time.monotonic()
    if remaining <= 0:
        return None
    command = ['gh', 'api', '--paginate', f'{run}/{path}?per_page=100', '--jq', jq]
    try:
        return subprocess.check_output(command, timeout=min(REQUEST_SECONDS, remaining),
                                       encoding='utf-8').splitlines()
    except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as exc:
        print(f'macOS runtime bundle API request failed: {exc}', file=sys.stderr, flush=True)
        return None


def wait_for_bundle(run):
    deadline = time.monotonic() + WAIT_SECONDS
    while time.monotonic() < deadline:
        # Read the producer's state first, so the artifact list includes an upload it
        # finished before completing.
        conclusions = query(run, 'jobs',
                            f'.jobs[] | select(.name == "{PRODUCER}" and .status == "completed") | .conclusion',
                            deadline)
        artifacts = query(run, 'artifacts',
                          f'.artifacts[] | select(.expired == false and .name == "{ARTIFACT}") | .name',
                          deadline)
        if artifacts is not None:
            if ARTIFACT in artifacts:
                return
            if conclusions:
                raise RuntimeError(f'{PRODUCER} finished with {conclusions[0]} without {ARTIFACT}')

        remaining = deadline - time.monotonic()
        if remaining > 0:
            time.sleep(min(POLL_SECONDS, remaining))
    raise RuntimeError(f'Timed out after {WAIT_SECONDS // 60} minutes waiting for {ARTIFACT}')


def main():
    run = f"repos/{os.environ['GITHUB_REPOSITORY']}/actions/runs/{os.environ['GITHUB_RUN_ID']}"
    start = time.monotonic()
    try:
        wait_for_bundle(run)
        with Path(os.environ['GITHUB_OUTPUT']).open('a', encoding='utf-8') as stream:
            stream.write(f'waited={time.monotonic() - start}\n')
    except (OSError, RuntimeError) as exc:
        print(f'::error::{exc}', file=sys.stderr)
        return 1
    finally:
        print(f'macos-runtime-wait: s={time.monotonic() - start:.0f}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
