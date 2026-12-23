#!/usr/bin/env bash
# Headless integration of the public prepare signals through the CLI.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BINARY="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
EXTENSION="$1"
if [ ! -x "$BINARY" ]; then
	echo 'SKIP: texture preparation requires the cached 4.5.1 release template'
	exit 77
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/rs-texture-prepare.XXXXXX")"
trap 'rm -rf -- "$WORK"' EXIT
fixture() {
	local name="$1" size="$2" color="$3"
	cat >"$WORK/$name.svg" <<SVG
<svg xmlns="http://www.w3.org/2000/svg" width="$size" height="$size">
  <rect width="$size" height="$size" fill="$color"/>
</svg>
SVG
	printf '%s/%s.svg\n' "$WORK" "$name" >>"$WORK/list.txt"
}
fixture red 128 red
fixture green 144 green
fixture small 16 blue

for run in cold warm lookup-warm lookup-cold; do
	log="$WORK/$run.log"
	cache="$WORK/cache"
	workers=()
	case "$run" in
	lookup-warm) workers=(--encode-workers 0) ;;
	lookup-cold) cache="$WORK/empty-cache"; workers=(--encode-workers 0) ;;
	esac
	if ! TMPDIR="$WORK" PREPARE_TIMEOUT_S=45 bash "$HERE/../../scripts/prepare-textures.sh" \
		--binary "$BINARY" --extension "$EXTENSION" --cache "$cache" --list "$WORK/list.txt" \
		"${workers[@]}" --out "$WORK/$run" >"$log" 2>&1; then
		cat "$log"
		exit 1
	fi
	cat "$log"
done

# The cache can open its index, but its payload directory refuses file creation even for root.
mkdir "$WORK/blocked-cache"
ln -s /proc/self/fd "$WORK/blocked-cache/sha256"
head -n 1 "$WORK/list.txt" >"$WORK/one.txt"
status=0
TMPDIR="$WORK" PREPARE_TIMEOUT_S=45 bash "$HERE/../../scripts/prepare-textures.sh" \
	--binary "$BINARY" --extension "$EXTENSION" --cache "$WORK/blocked-cache" --list "$WORK/one.txt" \
	--encode-workers 1 --out "$WORK/blocked" >"$WORK/blocked.log" 2>&1 || status=$?
cat "$WORK/blocked.log"

python3 - "$WORK" "$status" <<'PY'
import json
import sys
from pathlib import Path

root = Path(sys.argv[1])
blocked = (root / "blocked.log").read_text().splitlines()
assert any(line.startswith("prepare-textures: texture 1/1 store-failed ") for line in blocked), blocked
assert "prepare-textures: done files=1 failed=1" in blocked, blocked
assert int(sys.argv[2]) == 1, blocked
blocked_report = json.loads((root / "blocked" / "evidence" / "result.json").read_text())
assert blocked_report["texture_cache"]["entries"] == 0, blocked_report["texture_cache"]
blocked_stats = blocked_report["stream"]["gate8"]["delivery_stats"]
assert (blocked_stats["encodes_run"], blocked_stats["uastc_built"]) == (1, 1), blocked_stats

for arm, result, encodes, hits in [
    ("cold", "encoded", 2, 0),
    ("warm", "cache-hit", 0, 2),
    ("lookup-warm", "cache-hit", 0, 2),
    ("lookup-cold", "cache-miss", 0, 0),
]:
    logs = (root / f"{arm}.log").read_text().splitlines()
    progress = [line for line in logs if line.startswith((
        "prepare-textures: texture ", "prepare-textures: drained ", "prepare-textures: done "
    ))]
    events = sorted(line.split()[1:4] for line in progress[:-2])
    assert events == [
        ["texture", "1/3", result],
        ["texture", "2/3", result],
        ["texture", "3/3", "declined-small"],
    ], (arm, events)
    assert progress[-2:] == [
        f"prepare-textures: drained encodes={encodes} cache_hits={hits}",
        "prepare-textures: done files=3 failed=0",
    ], (arm, progress)
    run = root / arm / "evidence"
    textures = json.loads((run / "texture-cache.json").read_text())["textures"]
    assert len({entry["source_key"] for entry in textures if entry["source_key"]}) >= 3, (arm, textures)
    report = json.loads((run / "result.json").read_text())
    assert report["texture_cache"]["encodes"] == encodes, (arm, report["texture_cache"])
    stream = report["stream"]
    stats = stream["gate8"]["delivery_stats"]
    assert stream["status"] == "closed", (arm, stream["status"])
    assert (stats["encodes_run"], stats["cache_hits"]) == (encodes, hits), (arm, stats)
PY

# The ASTC codec through the same step, on the cache the UASTC runs filled: its own entries, a
# compressed body and a proof each, zero encodes when warm, and the UASTC entries untouched.
before="$(find "$WORK/cache/sha256" -type f -name '*.ktx2' | sort | xargs sha256sum)"
for run in astc-cold astc-warm; do
	TMPDIR="$WORK" PREPARE_TIMEOUT_S=45 bash "$HERE/../../scripts/prepare-textures.sh" \
		--binary "$BINARY" --extension "$EXTENSION" --cache "$WORK/cache" --list "$WORK/list.txt" \
		--codec astc --cache-encodings astc,opacity --out "$WORK/$run" >"$WORK/$run.log" 2>&1 || { cat "$WORK/$run.log"; exit 1; }
	cat "$WORK/$run.log"
done
[ "$before" = "$(find "$WORK/cache/sha256" -type f -name '*.ktx2' | sort | xargs sha256sum)" ]
[ "$(find "$WORK/cache/sha256" -name '*.grt.zst' | wc -l)" = 2 ]
python3 - "$WORK" <<'PY'
import json
import sys
from pathlib import Path

root = Path(sys.argv[1])
for arm, result, encodes, hits in [("astc-cold", "encoded", 2, 0), ("astc-warm", "cache-hit", 0, 2)]:
    lines = (root / f"{arm}.log").read_text().splitlines()
    events = sorted(line.split()[1:4] for line in lines if line.startswith("prepare-textures: texture "))
    assert events == [["texture", "1/3", result], ["texture", "2/3", result],
                      ["texture", "3/3", "declined-small"]], (arm, events)
    assert f"prepare-textures: drained encodes={encodes} cache_hits={hits}" in lines, (arm, lines)
    gate8 = json.loads((root / arm / "evidence" / "result.json").read_text())["stream"]["gate8"]
    stats = gate8["delivery_stats"]
    assert gate8["texture_delivery"] == "astc", gate8
    assert (stats["encodes_run"], stats["cache_hits"], stats["astc_built"]) == (encodes, hits, 2), (arm, stats)
rows = [json.loads(line) for line in (root / "cache/index-v1.jsonl").read_text().splitlines()]
astc = {row["source"]: row["hash"] for row in rows if row["encoding"] == "astc"}
proofs = {row["source"] for row in rows if row["encoding"] == "opacity" and row["params"].startswith("astcenc-")}
assert len(astc) == 2 and proofs == set(astc.values()), (astc, proofs)
PY
# A texture with a side over 4096 is prepared in both sizes, reported once, and warm for both.
cat >"$WORK/wide.svg" <<'SVG'
<svg xmlns="http://www.w3.org/2000/svg" width="4400" height="40"><rect width="4400" height="40" fill="teal"/></svg>
SVG
printf '%s\n' "$WORK/wide.svg" >"$WORK/wide.txt"
for run in wide-cold wide-warm; do
	TMPDIR="$WORK" PREPARE_TIMEOUT_S=45 bash "$HERE/../../scripts/prepare-textures.sh" \
		--binary "$BINARY" --extension "$EXTENSION" --cache "$WORK/wide-cache" --list "$WORK/wide.txt" \
		--codec astc --cache-encodings astc,opacity --out "$WORK/$run" >"$WORK/$run.log" 2>&1 || { cat "$WORK/$run.log"; exit 1; }
	cat "$WORK/$run.log"
done
python3 - "$WORK" <<'PY'
import json
import sys
from pathlib import Path

root = Path(sys.argv[1])
for arm, result, encodes, hits in [("wide-cold", "encoded", 2, 0), ("wide-warm", "cache-hit", 0, 2)]:
    lines = (root / f"{arm}.log").read_text().splitlines()
    events = [line.split()[1:4] for line in lines if line.startswith("prepare-textures: texture ")]
    assert events == [["texture", "1/1", result]], (arm, events)
    stats = json.loads((root / arm / "evidence" / "result.json").read_text())["stream"]["gate8"]["delivery_stats"]
    assert (stats["encodes_run"], stats["cache_hits"], stats["astc_built"]) == (encodes, hits, 2), (arm, stats)
    assert (stats["astc4096_encodes_run"], stats["astc4096_cache_hits"], stats["astc4096_built"]) == (
        encodes // 2, hits // 2, 1), (arm, stats)
rows = [json.loads(line) for line in (root / "wide-cache/index-v1.jsonl").read_text().splitlines()]
astc = {row["params"]: row for row in rows if row["encoding"] == "astc"}
base = "astcenc-5.3.0/4x4/ldr-linear/fastest"
assert sorted(astc) == [base, base + "/max4096"], astc
assert len({row["source"] for row in astc.values()}) == 1, astc
proofs = {row["source"]: row["params"] for row in rows if row["encoding"] == "opacity"}
assert proofs[astc[base]["hash"]] == "astcenc-5.3.0/astc4x4-linear/gom1/cell2", proofs
assert proofs[astc[base + "/max4096"]["hash"]].endswith("/cell2/max4096/4400x40"), proofs
PY
# Without the prepare step the mode opens a live stream that declares it.
mkdir -p "$WORK/astc-live" "$WORK/astc-project"
printf 'config_version=5\n' >"$WORK/astc-project/project.godot"
env -u DISPLAY -u WAYLAND_DISPLAY GRC_MODE=arm GRC_EXTENSION="$EXTENSION" \
	GRC_CALIBRATION="$HERE/../../calibration/godot-4.5.1-stable-linux-release.json" \
	GRC_EVIDENCE_DIR="$WORK/astc-live" GRC_LIVE_LISTEN=127.0.0.1:0 GRC_STREAM_VERSION=24 GRC_HOOK_LOG=off \
	GRC_TEXTURE_DELIVERY=astc GRC_TEXTURE_ENCODE_WORKERS=1 RS_PREPARE_LIST="$WORK/list.txt" \
	timeout 20 "$BINARY" --headless --path "$WORK/astc-project" --script "$HERE/../../scripts/prepare_textures.gd" \
	>"$WORK/astc-live.log" 2>&1 || true
grep -q 'stream: astc encode_workers=1' "$WORK/astc-live.log" || { cat "$WORK/astc-live.log"; exit 1; }
if grep -q 'refused texture delivery policy' "$WORK/astc-live.log"; then cat "$WORK/astc-live.log"; exit 1; fi

# A cache for UASTC alone must skip the real engine decode's .grt write. The next
# process decodes DXT1 again, gets a UASTC cache hit and serves both variants.
mkdir -p "$WORK/policy-project" "$WORK/lookup-get"
printf 'config_version=5\n' >"$WORK/policy-project/project.godot"
printf '%s\n' "$WORK/block.res" >"$WORK/block.txt"
FIXTURE="$HERE/rs_texture_cache_get.gd"
env -u DISPLAY -u WAYLAND_DISPLAY -u GRC_EXTENSION RS_TEST_IMAGE="$WORK/block.res" \
	timeout 20 "$BINARY" --headless --path "$WORK/policy-project" --script "$FIXTURE"
TMPDIR="$WORK" PREPARE_TIMEOUT_S=45 bash "$HERE/../../scripts/prepare-textures.sh" \
	--binary "$BINARY" --extension "$EXTENSION" --cache "$WORK/selective" --list "$WORK/block.txt" \
	--cache-encodings uastc --out "$WORK/selective-prepare"
mapfile -t payloads < <(find "$WORK/selective/sha256" -type f)
if [[ ${#payloads[@]} != 1 || ${payloads[0]} != *.ktx2 ]]; then
	printf 'FAIL: expected only one KTX2 in the persisted cache, found %s\n' "${payloads[*]}"
	exit 1
fi
env -u DISPLAY -u WAYLAND_DISPLAY \
	GRC_MODE=arm GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$HERE/../../calibration/godot-4.5.1-stable-linux-release.json" \
	GRC_EVIDENCE_DIR="$WORK/lookup-get" GRC_LIVE_LISTEN=127.0.0.1:0 GRC_STREAM_VERSION=24 GRC_HOOK_LOG=off \
	GRC_TEXTURE_DELIVERY=basis-uastc GRC_TEXTURE_ENCODE_DRAIN=1 GRC_TEXTURE_ENCODE_WORKERS=0 \
	GRC_TEXTURE_CACHE_DIR="$WORK/selective" GRC_TEXTURE_CACHE_ENCODINGS=uastc GRC_HTTP_ENCODING=off \
	RS_TEST_IMAGE="$WORK/block.res" RS_TEST_KTX2="${payloads[0]}" \
	RS_TEST_HELLO="$HERE/../../protocol/golden-24/control/valid/hello-native-all.json" \
	timeout 20 "$BINARY" --headless --path "$WORK/policy-project" --script "$FIXTURE"
test -z "$(find "$WORK/selective/sha256" -name '*.grt' -print -quit)"

# Observe the CLI scratch disk before it cleans up. A synthetic sweep exercises
# the per-texture path many times and still leaves just the selected cache bodies.
python3 - "$WORK" <<'PY'
import sys
from pathlib import Path

root = Path(sys.argv[1])
paths = [(root / "block.res").as_posix()]
for i in range(240):
    path = root / f"small-{i}.svg"
    path.write_text(
        '<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">'
        f'<rect width="16" height="16" fill="#{i:06x}"/></svg>'
    )
    paths.append(path.as_posix())
(root / "many.txt").write_text("\n".join(paths) + "\n")
PY
cat >"$WORK/measure-binary" <<'SH'
#!/usr/bin/env bash
set -euo pipefail
"$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64" "$@"
python3 - "$GRC_EVIDENCE_DIR" <<'PY'
import json
import sys
from pathlib import Path

evidence = Path(sys.argv[1])
work = evidence.parent
total = lambda paths: sum(p.stat().st_size for p in paths if p.is_file())
disk = {
    "store_bytes": total((work / "store").rglob("*")),
    "recording_bytes": total(work.glob("prepare.rs*")),
}
(evidence / "prepare-disk.json").write_text(json.dumps(disk))
PY
SH
chmod +x "$WORK/measure-binary"
TMPDIR="$WORK" PREPARE_TIMEOUT_S=45 bash "$HERE/../../scripts/prepare-textures.sh" \
	--binary "$WORK/measure-binary" --extension "$EXTENSION" --cache "$WORK/sweep-cache" \
	--list "$WORK/many.txt" --cache-encodings uastc --out "$WORK/sweep" >"$WORK/sweep.log" 2>&1
tail -4 "$WORK/sweep.log"
python3 - "$WORK" <<'PY'
import json
import sys
from pathlib import Path

root = Path(sys.argv[1])
log = (root / "sweep.log").read_text()
assert "prepare-textures: done files=241 failed=0" in log
disk = json.loads((root / "sweep/evidence/prepare-disk.json").read_text())
print(f"prepare sweep disk: {disk}")
assert disk == {"store_bytes": 0, "recording_bytes": 0}, disk
assert len(list((root / "sweep-cache/sha256").glob("*.ktx2"))) == 1
PY

# The exact 64 MiB of RGBA8 data needs more room for the GRT1 header. Check
# the prepare-only default and confirm an explicit lower ceiling still applies.
mkdir -p "$WORK/format-cache" "$WORK/formats"
for limit in "" 67108864; do
	env -u DISPLAY -u WAYLAND_DISPLAY \
		GRC_MODE=arm GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$HERE/../../calibration/godot-4.5.1-stable-linux-release.json" \
		GRC_EVIDENCE_DIR="$WORK/formats" GRC_STREAM_VERSION=24 GRC_HOOK_LOG=off GRC_TEXTURE_PREPARE_ONLY=1 \
		GRC_TEXTURE_DELIVERY=basis-uastc GRC_TEXTURE_ENCODE_DRAIN=1 GRC_TEXTURE_ENCODE_WORKERS=0 \
		GRC_TEXTURE_CACHE_DIR="$WORK/format-cache" GRC_RESOURCE_MAX_PAYLOAD_BYTES="$limit" \
		timeout 20 "$BINARY" --headless --path "$WORK/policy-project" --script "$HERE/rs_texture_prepare_formats.gd"
done
