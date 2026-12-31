#!/usr/bin/env bash
# Capture a moving marked background and check the native presentation on both renderers.
# Build rs-net, capture and rs-core-ext first. Usage: run-static-background.sh [--out DIR]
set -euo pipefail

GATE=static-background
FIXTURE=static-background
FIXTURE_ENV=(GRC_ITEM_META=groups GRC_ITEM_META_FILE_GROUPS=scenewire_background_root)
source "$(dirname "${BASH_SOURCE[0]}")/../lib/static-playback.sh"
