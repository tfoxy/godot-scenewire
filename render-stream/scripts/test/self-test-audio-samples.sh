#!/usr/bin/env bash
# This optional native leg uses only preinstalled tools and the cached official template.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ROOT="$(realpath "$HERE/../..")"
BINARY="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
if [ ! -x "$BINARY" ] || ! command -v ffmpeg >/dev/null; then
  echo 'SKIP: audio sample seam requires cached official template and ffmpeg'
  exit 77
fi
BASE="$ROOT/.local/audio-samples-self-test"
mkdir -p "$BASE"
BASE="$(realpath "$BASE")"
OUT="$(mktemp -d "$BASE/run.XXXXXXXX")"
echo "audio-samples: run directory $OUT"

# Failed and incomplete imports must expose Godot's output without opening its log.
mkdir -p "$OUT/bin"
REAL_MISE="$(command -v mise)"
cat > "$OUT/bin/mise" <<'SH'
#!/usr/bin/env bash
for arg in "$@"; do
  if [ "$arg" = --import ]; then
    echo "audio-samples: planted import exit=$PLANTED_EXIT"
    exit "$PLANTED_EXIT"
  fi
done
exec "$REAL_MISE" "$@"
SH
chmod +x "$OUT/bin/mise"
for status in 1 0; do
  fault="$OUT/import-exit-$status"
  if PLANTED_EXIT="$status" REAL_MISE="$REAL_MISE" PATH="$OUT/bin:$PATH" bash "$HERE/run-audio-samples.sh" \
      --import-only --binary "$BINARY" --out "$fault" > "$fault.log" 2>&1; then
    echo "audio-samples: planted import exit=$status unexpectedly passed" >&2
    exit 1
  fi
  if ! grep -Fxq "audio-samples: import exit=$status" "$fault.log" ||
     ! grep -Fxq "audio-samples: planted import exit=$status" "$fault.log" ||
     ! grep -Fq "$fault/import/stdout.log" "$fault.log"; then
    cat "$fault.log" >&2
    echo "audio-samples: planted import exit=$status diagnostics missing" >&2
    exit 1
  fi
  if [ "$status" = 0 ] && ! grep -Fxq "audio-samples: import result missing for tone.wav; log: $fault/import/stdout.log" "$fault.log"; then
    cat "$fault.log" >&2
    echo 'audio-samples: missing import result reason missing' >&2
    exit 1
  fi
done
echo 'audio-samples: failed and incomplete imports report their logs and paths'

bash "$HERE/run-audio-samples.sh" --mode all --binary "$BINARY" --out "$OUT"
# Retain evidence of failed runs, including when another invocation is already running.
rm -rf -- "$OUT"
