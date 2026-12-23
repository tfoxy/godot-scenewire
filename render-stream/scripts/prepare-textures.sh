#!/usr/bin/env bash
# The texture prepare step: fills the persisted host texture
# cache (D8) from files, before any session runs, by loading each one exactly as a game would under
# the capture, on the pinned stock 4.5.1 release template, headless (never a window).
#
# Usage: render-stream/scripts/prepare-textures.sh --cache <dir> \
#          (--project <godot project dir> | --images <dir> | --list <file>) [options]
#   --cache DIR         the cache directory (GRC_TEXTURE_CACHE_DIR). Outside any repository.
#   --project DIR       every <DIR>/.godot/imported/*.ctex (the project must be imported)
#   --images DIR        every png/jpg/jpeg/webp/bmp/tga/svg file under DIR
#   --list FILE         an explicit list: one absolute path per line (.ctex, an Image saved as .res,
#                       or an image file). This is
#                       the form a later all-pack / selective-pack warming feeds (design K3).
#   --cache-encodings LIST  comma-separated encodings to persist (default: all)
#   --max-bytes N       GRC_TEXTURE_CACHE_MAX_BYTES (LRU budget; default unbounded)
#   --workers N         GRC_TEXTURE_WORKERS (default: synchronous)
#   --codec NAME        the variant to warm: uastc (default) or astc
#   --no-uastc          skip the warm-up of generated variants
#   --encode-workers N  GRC_TEXTURE_ENCODE_WORKERS, 1..64 (default 2), or 0 for cache lookup only
#   --uastc-level N     GRC_TEXTURE_UASTC_LEVEL 0..4 (default: the capture's; the cache is keyed by it).
#                       Only for --codec uastc
#   --out DIR           keep the run's logs and the capture's evidence here (default: removed)
#   --binary PATH       the 4.5.1 release template (default: the pinned one)
#   --extension PATH    the capture's .gdextension (default: capture/build)
#   --calibration PATH  the calibration record (default: the committed one)
#
# What the capture does with a texture is what a live session does: the D7 source key (the SHA-256
# of the hooked image as a GRT1 payload in its own format) is computed, a block-compressed source's
# host decode is stored under (source key, decoded, params_id), and anything else is its own source
# (nothing to derive yet; the key is what a later Basis encode will be filed under). The summary
# printed at the end is the capture's own result.json `texture_cache` block.
#
# By default prepare uses the render-stream/9 capture policy under GRC_TEXTURE_DELIVERY=basis-uastc with
# GRC_TEXTURE_ENCODE_DRAIN=1, so every admitted texture (D12) is encoded and stored in the cache
# under (source key, uastc, params_id) and the run waits for the encode pool before it ends. A
# session on this cache (same level) then runs zero UASTC encodes. Encoding costs ~1 s per
# megapixel per thread at the default level, so a large pack takes minutes. With --codec astc the
# policy is GRC_TEXTURE_DELIVERY=astc, the entries are (source key, astc, params_id), and an encode
# is several times faster. A texture with a side over 4096 gets two entries, the full size and the
# one reduced to 4096, whose params_id ends in /max4096. Its reported status and the drained counts
# cover both: `encoded` when either was encoded, `cache-hit` when both were in the cache.
#
# The run strips every inherited GRC_*/RS_* variable and DISPLAY/WAYLAND_DISPLAY. The cache
# is the only destination for payload bodies. Logs and evidence use a private temp directory.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXPERIMENT="$(cd "$HERE/.." && pwd)"

CACHE=""
MODE=""
SOURCE=""
MAX_BYTES=""
CACHE_ENCODINGS=""
WORKERS=""
UASTC=1
CODEC=uastc
ENCODE_WORKERS=""
UASTC_LEVEL=""
OUT_KEEP=""
BINARY="${HOME}/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
EXTENSION="$EXPERIMENT/capture/build/render_stream_capture.gdextension"
CALIBRATION="$EXPERIMENT/calibration/godot-4.5.1-stable-linux-release.json"
TIMEOUT_S="${PREPARE_TIMEOUT_S:-3600}"

usage() { sed -n '2,/^set -euo/p' "${BASH_SOURCE[0]}" | sed '$d' | sed 's/^# \{0,1\}//'; }
die() { echo "prepare-textures: $*" >&2; exit 2; }

while [ $# -gt 0 ]; do
	case "$1" in
	--cache) CACHE="${2:-}"; shift 2 ;;
	--project) MODE=project; SOURCE="${2:-}"; shift 2 ;;
	--images) MODE=images; SOURCE="${2:-}"; shift 2 ;;
	--list) MODE=list; SOURCE="${2:-}"; shift 2 ;;
	--cache-encodings) CACHE_ENCODINGS="${2:-}"; shift 2 ;;
	--max-bytes) MAX_BYTES="${2:-}"; shift 2 ;;
	--workers) WORKERS="${2:-}"; shift 2 ;;
	--codec) CODEC="${2:-}"; shift 2 ;;
	--no-uastc) UASTC=0; shift ;;
	--encode-workers) ENCODE_WORKERS="${2:-}"; shift 2 ;;
	--uastc-level) UASTC_LEVEL="${2:-}"; shift 2 ;;
	--out) OUT_KEEP="${2:-}"; shift 2 ;;
	--binary) BINARY="${2:-}"; shift 2 ;;
	--extension) EXTENSION="${2:-}"; shift 2 ;;
	--calibration) CALIBRATION="${2:-}"; shift 2 ;;
	-h | --help) usage; exit 0 ;;
	*) die "unknown argument: $1" ;;
	esac
done

[ -n "$CACHE" ] || die "--cache <dir> is required"
[ -n "$MODE" ] && [ -n "$SOURCE" ] || die "one of --project, --images or --list is required"
case "$CODEC" in
uastc) DELIVERY=basis-uastc ;;
astc) DELIVERY=astc ;;
*) die "--codec must be uastc or astc, not '$CODEC'" ;;
esac
[ "$CODEC" = uastc ] || [ -z "$UASTC_LEVEL" ] || die "--uastc-level needs --codec uastc"
[ -x "$BINARY" ] || die "binary not found or not executable: $BINARY"
[ -f "$EXTENSION" ] || die "extension not found: $EXTENSION (run scripts/build-capture.sh)"
[ -f "$CALIBRATION" ] || die "calibration not found: $CALIBRATION"
# Never inside a repository: the cache holds generated texture bytes. Checked on the nearest
# existing ancestor, before anything is created.
probe="$CACHE"
while [ ! -d "$probe" ]; do probe="$(dirname "$probe")"; done
if git -C "$probe" rev-parse --show-toplevel >/dev/null 2>&1; then
	die "--cache $CACHE is inside a git repository; use a directory outside every repository"
fi
mkdir -p "$CACHE"
CACHE="$(cd "$CACHE" && pwd)"
EXTENSION="$(realpath "$EXTENSION")"
CALIBRATION="$(realpath "$CALIBRATION")"
BINARY="$(realpath "$BINARY")"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/prepare-textures.XXXXXX")"
cleanup() {
	if [ -n "${CHILD_PID:-}" ] && kill -0 "$CHILD_PID" 2>/dev/null; then
		kill "$CHILD_PID" 2>/dev/null || true
	fi
	rm -rf "$WORK"
}
trap cleanup EXIT

LIST="$WORK/list.txt"
case "$MODE" in
project)
	[ -d "$SOURCE/.godot/imported" ] || die "$SOURCE has no .godot/imported (import the project first)"
	find "$(cd "$SOURCE" && pwd)/.godot/imported" -maxdepth 1 -name '*.ctex' | LC_ALL=C sort >"$LIST"
	;;
images)
	[ -d "$SOURCE" ] || die "--images $SOURCE is not a directory"
	find "$(cd "$SOURCE" && pwd)" -type f \( -iname '*.png' -o -iname '*.jpg' -o -iname '*.jpeg' \
		-o -iname '*.webp' -o -iname '*.bmp' -o -iname '*.tga' -o -iname '*.svg' \) |
		LC_ALL=C sort >"$LIST"
	;;
list)
	[ -f "$SOURCE" ] || die "--list $SOURCE is not a file"
	cp "$SOURCE" "$LIST"
	;;
esac
COUNT="$(wc -l <"$LIST" | tr -d ' ')"
[ "$COUNT" -gt 0 ] || die "no texture files found"

# A scratch project: the script loads files by absolute path, so it needs no project of its own.
PROJECT="$WORK/project"
mkdir -p "$PROJECT" "$WORK/evidence"
cat >"$PROJECT/project.godot" <<'PROJ'
config_version=5

[application]
config/name="prepare-textures"
run/flush_stdout_on_print=true

[rendering]
renderer/rendering_method="gl_compatibility"
PROJ

ENVV=(
	GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
	GRC_EVIDENCE_DIR="$WORK/evidence" GRC_TEXTURE_PREPARE_ONLY=1
	GRC_TEXTURE_DECODE=engine GRC_TEXTURE_CACHE_DIR="$CACHE"
	RS_PREPARE_LIST="$LIST" RS_PREPARE_LOG="$WORK/prepare.jsonl" GRC_STREAM_VERSION=24
)
if [ "$UASTC" = 1 ]; then
	ENVV+=(GRC_TEXTURE_DELIVERY="$DELIVERY"
		GRC_TEXTURE_ENCODE_DRAIN=1)
	[ -n "$ENCODE_WORKERS" ] && ENVV+=(GRC_TEXTURE_ENCODE_WORKERS="$ENCODE_WORKERS")
	[ -n "$UASTC_LEVEL" ] && ENVV+=(GRC_TEXTURE_UASTC_LEVEL="$UASTC_LEVEL")
fi
[ -n "$CACHE_ENCODINGS" ] && ENVV+=(GRC_TEXTURE_CACHE_ENCODINGS="$CACHE_ENCODINGS")
[ -n "$MAX_BYTES" ] && ENVV+=(GRC_TEXTURE_CACHE_MAX_BYTES="$MAX_BYTES")
[ -n "$WORKERS" ] && ENVV+=(GRC_TEXTURE_WORKERS="$WORKERS")

# Strip every inherited GRC_*/RS_* and any display; pass only ENVV.
UNSET=()
while IFS= read -r name; do UNSET+=(-u "$name"); done < <(env | sed -n 's/^\(\(GRC\|RS\)_[A-Za-z0-9_]*\)=.*/\1/p')
echo "prepare-textures: $COUNT files, cache $CACHE"
mkfifo "$WORK/stdout"
tee "$WORK/stdout.log" <"$WORK/stdout" |
	awk '/^\[prepare\] (texture|drained|done) / { sub(/^\[prepare\] /, "prepare-textures: "); print; fflush() }' &
OUTPUT_PID=$!
env "${UNSET[@]}" -u DISPLAY -u WAYLAND_DISPLAY "${ENVV[@]}" \
	timeout "$TIMEOUT_S" "$BINARY" --headless --path "$PROJECT" --script "$HERE/prepare_textures.gd" \
	>"$WORK/stdout" 2>&1 &
CHILD_PID=$!
RC=0
wait "$CHILD_PID" || RC=$?
CHILD_PID=""
wait "$OUTPUT_PID"

if [ -n "$OUT_KEEP" ]; then
	mkdir -p "$OUT_KEEP"
	cp -r "$WORK/evidence" "$OUT_KEEP/"
	cp "$WORK/stdout.log" "$WORK/prepare.jsonl" "$WORK/list.txt" "$OUT_KEEP/" 2>/dev/null || true
	echo "$RC" >"$OUT_KEEP/exit-code.txt"
fi
if [ "$RC" != 0 ]; then
	echo "prepare-textures: the run exited $RC" >&2
	tail -20 "$WORK/stdout.log" >&2
	exit "$RC"
fi
if command -v jq >/dev/null 2>&1 && [ -f "$WORK/evidence/result.json" ]; then
	jq -c '.texture_cache // empty' "$WORK/evidence/result.json" |
		sed 's/^/prepare-textures: cache /'
fi
if [ -f "$CACHE/index-v1.jsonl" ]; then
	echo "prepare-textures: index rows $(wc -l <"$CACHE/index-v1.jsonl" | tr -d ' ')"
fi
