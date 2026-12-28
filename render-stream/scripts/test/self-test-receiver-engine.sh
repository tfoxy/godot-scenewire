#!/usr/bin/env bash
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
source "$here/lib/gamescope.sh"
LEGS_LOG=self-test-receiver-engine
tmp="$(mktemp -d)"
OUT="$tmp"
source "$here/lib/legs.sh"
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/host" "$tmp/staged/receiver"
cp /bin/true "$tmp/template"
cp /bin/false "$tmp/other"
export RS_RECEIVER_TEMPLATE="$tmp/template" RS_RECEIVER_EDITOR="$tmp/editor"
cat >"$tmp/editor" <<'EDITOR'
#!/bin/bash
if [[ "$1" == --headless ]]; then
	mkdir -p "$3/.godot"
	echo import >>"$3/imports"
else
	printf '%s\n' "$*" >"$2/rendered"
fi
EDITOR
chmod +x "$tmp/editor"
BINARY="$tmp/template"
refuse() {
	if "$@" 2>/dev/null; then echo "unexpected success: $*" >&2; exit 1; fi
}
receiver_prepare "$tmp/staged/receiver"
[[ "$RECEIVER_BINARY" -ef "$BINARY" ]]
receiver_guard "$tmp/host" "$BINARY" --path "$tmp/host"
receiver_guard "$RECEIVER_DIR" "$RECEIVER_BINARY" --headless
refuse receiver_guard "$RECEIVER_DIR" "$BINARY" --path "$RECEIVER_DIR"
refuse receiver_guard "$RECEIVER_DIR" mise exec -- godot --path "$RECEIVER_DIR"
refuse receiver_guard "$tmp/host" "$RECEIVER_BINARY" --path "$tmp/host"
refuse receiver_guard "$tmp/host" "$RECEIVER_EDITOR" --path "$tmp/host"
# A paired run can explicitly supply the same editor for both projects.
HOST_EDITOR="$RECEIVER_EDITOR" receiver_guard "$tmp/host" "$RECEIVER_EDITOR" --path "$tmp/host" --import
refuse receiver_guard "$RECEIVER_DIR" "$RECEIVER_BINARY" --path "$RECEIVER_DIR"
refuse receiver_guard "$RECEIVER_DIR" "$RECEIVER_BINARY" --script res://test.gd
refuse receiver_guard "$RECEIVER_DIR" "$RECEIVER_BINARY" --path
invocation() ( write_invocation "$tmp" "$@" )
refuse invocation "$BINARY" --path "$RECEIVER_DIR"
refuse invocation mise exec -- godot --path "$RECEIVER_DIR"
refuse invocation "$RECEIVER_BINARY" --path "$tmp/host"
# Other spellings of the receiver's folder are the receiver too.
refuse invocation "$BINARY" --path "$RECEIVER_DIR/"
( cd "$tmp/staged" && refuse invocation mise exec -- godot --path receiver --import )
invocation "$RECEIVER_BINARY" --headless
grep -Fxq "PWD=$RECEIVER_DIR" "$tmp/env.txt"
grep -Fq "$(receiver_sha "$BINARY")" "$tmp/receiver-binary.json"
bash "$here/lib/receiver-engine.sh" check "$RECEIVER_DIR" "$RECEIVER_EDITOR" "$tmp" --path "$RECEIVER_DIR" --script res://test.gd
refuse bash "$here/lib/receiver-engine.sh" check "$RECEIVER_DIR" "$BINARY" "$tmp" --headless
gs_require_live() { :; }
gs_launch_godot :1 "$RECEIVER_EDITOR" "$RECEIVER_DIR" "$tmp/log" --script res://test.gd
wait "$GS_LAST_GODOT_PID"
[[ "$(<"$RECEIVER_DIR/rendered")" == "--path $RECEIVER_DIR --rendering-driver opengl3 --display-driver x11 --script res://test.gd" ]]
receiver_import
receiver_import
[[ "$(<"$RECEIVER_DIR/imports")" == import ]]
echo "# changed editor" >>"$tmp/editor"
receiver_prepare "$RECEIVER_DIR"
receiver_import "$tmp/import.log"
[[ "$(wc -l <"$RECEIVER_DIR/imports")" == 2 ]]
# A running program keeps the old inode until it exits.
cp /bin/sleep "$tmp/sleep"
RS_RECEIVER_TEMPLATE="$tmp/sleep" receiver_prepare "$RECEIVER_DIR"
"$RECEIVER_BINARY" 10 &
pid=$!
RS_RECEIVER_TEMPLATE="$tmp/other" refuse receiver_prepare "$RECEIVER_DIR"
# Another project that links the same file is free to change.
mkdir -p "$tmp/idle"
( RS_RECEIVER_TEMPLATE="$tmp/sleep" receiver_prepare "$tmp/idle"
	RS_RECEIVER_TEMPLATE="$tmp/other" receiver_prepare "$tmp/idle" )
kill "$pid"
wait "$pid" || true
receiver_render_args "$RECEIVER_EDITOR" "$RECEIVER_DIR" --script res://test.gd
[[ "${RENDER_ARGV[*]}" = "$RECEIVER_EDITOR --path $RECEIVER_DIR --rendering-driver opengl3 --display-driver x11 --script res://test.gd" ]]
RS_RECEIVER_TEMPLATE="$tmp/other" receiver_prepare "$RECEIVER_DIR"
[[ "$RECEIVER_BINARY" -ef "$tmp/other" ]]
# Exercise the composite action's actual import command in a clean checkout
# with a stand-in editor. No installed engines or native extension are needed.
(
	mkdir -p "$tmp/render-stream/receiver"
	ln -s "$here" "$tmp/render-stream/scripts"
	cd "$tmp"
	workflow_import="$(awk '
		/^    - name: Receiver project import$/ { step=1; next }
		step && /^      run: [|]$/ { script=1; next }
		step && /^    - / { exit }
		script && /^        / { print substr($0, 9) }
	' "$here/../../.github/actions/rs-setup/action.yml")"
	[[ -n "$workflow_import" ]] || { echo "missing receiver import in rs-setup" >&2; exit 1; }
	GITHUB_WORKSPACE="$PWD" bash -eu -c "$workflow_import"
	[[ "$(<render-stream/receiver/imports)" == import ]]
	[[ "$(<render-stream/receiver/.godot/receiver-editor.sha256)" == "$(receiver_sha "$RS_RECEIVER_EDITOR")" ]]
)
echo "receiver-engine: PASS"
