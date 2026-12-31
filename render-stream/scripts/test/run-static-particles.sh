#!/usr/bin/env bash
# Capture gate8-pt and test GPU particle playback on both native renderers.
# Build rs-net, capture and rs-core-ext first. Usage: run-static-particles.sh [--out DIR]
set -euo pipefail

GATE=static-particles
FIXTURE=gate8-pt
FIXTURE_ENV=(RS_FIXTURE_VARIABLE_FPS=1)
source "$(dirname "${BASH_SOURCE[0]}")/../lib/static-playback.sh"
