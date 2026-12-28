#!/usr/bin/env bash
# Linux receiver engines. The host's template and mise editor are independent.
RECEIVER_VERSION=4.8-stable
RECEIVER_TEMPLATE_SHA256=b82e14a8372e07ac58abf333459175bbe2c156e2c66258390dcc7adb4900a535
RECEIVER_EDITOR_SHA256=282e94c68452b889e85f8ce42bc08ddc3bab8fce0633c567ddd4856c02e1942a
RECEIVER_EDITOR_ZIP_SHA256=df6cc1aa1dab73ae61bfe9607a4cbcd8e9d8312f1c2792bc7234c2c3bb3b8893
RECEIVER_TPZ_SHA256=b8469c093e25fab3b78c8e3e12474cd962550116ba363eac7bb83adc9c730c78

receiver_sha() {
	local sum
	sum="$(sha256sum -- "$1")" || return 1
	printf '%s\n' "${sum%% *}"
}

receiver_verify() {
	local file="$1" pin="$2" override="$3" install="$4" hash
	if [[ -f "$file" && -x "$file" ]] && hash="$(receiver_sha "$file")" &&
		[[ -n "$override" || "$hash" == "$pin" ]]; then
		echo "$hash"
		return
	fi
	echo "receiver: missing or wrong engine at $file. $install" >&2
	return 1
}

receiver_editor_setup() {
	RECEIVER_DIR="$1"
	RECEIVER_EDITOR="${RS_RECEIVER_EDITOR:-$HOME/.local/share/mise/installs/godot/$RECEIVER_VERSION/bin/godot}"
	RECEIVER_EDITOR_HASH="$(receiver_verify "$RECEIVER_EDITOR" "$RECEIVER_EDITOR_SHA256" "${RS_RECEIVER_EDITOR:-}" \
		"Run mise install godot@$RECEIVER_VERSION.")" || return 1
	RECEIVER_EDITOR="$(realpath "$RECEIVER_EDITOR")"
}

receiver_template_setup() {
	RECEIVER_TEMPLATE_SOURCE="${RS_RECEIVER_TEMPLATE:-$HOME/.cache/godot-render-stream/templates/$RECEIVER_VERSION/linux_release.x86_64}"
	RECEIVER_TEMPLATE_HASH="$(receiver_verify "$RECEIVER_TEMPLATE_SOURCE" "$RECEIVER_TEMPLATE_SHA256" "${RS_RECEIVER_TEMPLATE:-}" \
		"Extract linux_release.x86_64 from Godot_v${RECEIVER_VERSION}_export_templates.tpz.")" || return 1
}

# Whether a process runs this project's link. Other projects link the same file, so its path decides.
receiver_running() {
	local exe binary
	binary="$(realpath "$RECEIVER_DIR")/${RECEIVER_BINARY##*/}"
	for exe in /proc/[0-9]*/exe; do
		if [[ "$(readlink "$exe" 2>/dev/null)" == "$binary" ]]; then return 0; fi
	done
	return 1
}

receiver_same_dir() {
	[[ "$1" == "$RECEIVER_DIR" || ( -d "$1" && "$1" -ef "$RECEIVER_DIR" ) ]]
}

receiver_link() (
	flock -x 9 || exit 1
	if [[ -f "$RECEIVER_BINARY" && ! -L "$RECEIVER_BINARY" && -x "$RECEIVER_BINARY" &&
		"$(receiver_sha "$RECEIVER_BINARY")" == "$RECEIVER_TEMPLATE_HASH" ]]; then return 0; fi
	if [[ -e "$RECEIVER_BINARY" ]] && receiver_running; then
		echo "receiver: $RECEIVER_BINARY is in use. Run another engine in a separate worktree." >&2
		exit 1
	fi
	local tmp
	tmp="$(mktemp -d "$RECEIVER_DIR/.engine.XXXXXXXX")" || exit 1
	trap 'rm -rf "$tmp"' EXIT
	ln -L "$RECEIVER_TEMPLATE_SOURCE" "$tmp/engine" 2>/dev/null || cp "$RECEIVER_TEMPLATE_SOURCE" "$tmp/engine" || exit 1
	mv -Tf "$tmp/engine" "$RECEIVER_BINARY"
) 9<"$RECEIVER_DIR"

receiver_prepare() {
	receiver_editor_setup "$1" || return 1
	receiver_template_setup || return 1
	RECEIVER_BINARY="$RECEIVER_DIR/receiver-engine.x86_64"
	receiver_link || return 1
	if [[ -n "${2:-}" ]]; then
		receiver_evidence "$2" "$RECEIVER_BINARY" "$RECEIVER_TEMPLATE_HASH"
		printf '{"path": "%s", "sha256": "%s"}\n' "$RECEIVER_EDITOR" "$RECEIVER_EDITOR_HASH" >"$2/receiver-editor.json"
	fi
}

receiver_evidence() {
	local path="$2"
	if [[ -n "${RECEIVER_PRIVATE_DIR:-}" ]]; then path="${path/#"$RECEIVER_PRIVATE_DIR"/<private>}"; fi
	printf '{"path": "%s", "sha256": "%s"}\n' "$path" "$3" >"$1/receiver-binary.json"
}

# receiver_import [log]: imports the project unless this editor did. The output goes to the log.
receiver_import() {
	if [[ -n "${1:-}" ]]; then
		receiver_import >"$1" 2>&1 && return 0
		tail -n 20 "$1" >&2
		return 1
	fi
	local marker="$RECEIVER_DIR/.godot/receiver-editor.sha256"
	if [[ -f "$marker" && "$(<"$marker")" == "$RECEIVER_EDITOR_HASH" ]]; then return 0; fi
	rm -f "$marker"
	receiver_guard "$RECEIVER_DIR" "$RECEIVER_EDITOR" --headless --path "$RECEIVER_DIR" --import || return 1
	timeout 300 "$RECEIVER_EDITOR" --headless --path "$RECEIVER_DIR" --import || return 1
	echo "$RECEIVER_EDITOR_HASH" >"$marker"
}

receiver_role() {
	[[ -n "${RECEIVER_DIR:-}" ]] || return 1
	[[ "${1:-}" == "$RECEIVER_DIR/"* ]] && return 0
	local prev="" arg
	for arg in "$@"; do
		[[ "$arg" != -- ]] || continue
		if [[ "$prev" == --path ]] && receiver_same_dir "$arg"; then return 0; fi
		prev="$arg"
	done
	return 1
}

# Validate the intended project as well as the actual argv, including direct launches.
receiver_guard() {
	local project="$1" program="$2" arg prev="" path="" paths=0 script=0
	shift
	RECEIVER_CWD=""
	RECEIVER_LAUNCH_HASH=""
	[[ -n "${RECEIVER_DIR:-}" ]] || return 0
	for arg in "$@"; do
		if [[ "$prev" == --path ]]; then path="$arg"; fi
		if [[ "$arg" == --path ]]; then paths=$((paths+1)); fi
		[[ "$arg" != --script ]] || script=1
		prev="$arg"
	done
	if [[ -n "$project" ]] && receiver_same_dir "$project"; then
		if [[ "$program" == "$RECEIVER_DIR/receiver-engine.x86_64" && "$paths" == 0 && "$script" == 0 ]]; then
			RECEIVER_CWD="$RECEIVER_DIR"
			RECEIVER_LAUNCH_HASH="$(receiver_sha "$program")" || return 1
			[[ "$RECEIVER_LAUNCH_HASH" == "$RECEIVER_TEMPLATE_HASH" ]] && return 0
		elif [[ "$program" == "${RECEIVER_EDITOR:-}" && "$paths" == 1 ]] && receiver_same_dir "$path"; then
			RECEIVER_LAUNCH_HASH="$RECEIVER_EDITOR_HASH"
			return 0
		fi
	elif ! receiver_role "$@" && [[ "$program" != "${RECEIVER_EDITOR:-}" || "$program" == "${HOST_EDITOR:-}" ]]; then
		return 0
	fi
	echo "receiver: wrong engine or arguments for $project ($*). Use the project link without --path, or the receiver editor with --path for imports and --script." >&2
	return 1
}

receiver_render_args() {
	local program="$1" project="$2"
	shift 2
	RENDER_ARGV=("$program")
	if [[ "$program" != "$project/receiver-engine.x86_64" ]]; then RENDER_ARGV+=(--path "$project"); fi
	RENDER_ARGV+=(--rendering-driver opengl3 --display-driver x11 "$@")
}

# Compare a saved run with both engines, including when resuming a split run.
receiver_matches() {
	python3 - "$1" "$RECEIVER_TEMPLATE_HASH" "$RECEIVER_EDITOR_HASH" "${2:-}" <<'PYTHON'
import json, sys
from pathlib import Path
root, template, editor, key = sys.argv[1:]
def load(name):
    return json.loads((Path(root) / name).read_text())
try:
    if load("receiver-binary.json")["sha256"] != template or load("receiver-editor.json")["sha256"] != editor:
        sys.exit(1)
    if key:
        source = load("gate7-source.json")
        inputs = source["source_inputs"]
        if (source["source_key"] != key or inputs["receiver_template_sha256"] != template
                or inputs["receiver_editor_sha256"] != editor):
            sys.exit(1)
except (OSError, KeyError, TypeError, ValueError):
    sys.exit(1)
PYTHON
}

# Also used by the TypeScript launchers and source cache.
if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
	set -eu
	case "$1" in
	identity)
		receiver_editor_setup ""
		receiver_template_setup
		echo "$RECEIVER_TEMPLATE_HASH $RECEIVER_EDITOR_HASH"
		;;
	check)
		RECEIVER_DIR="$2"
		if [[ "$3" == "$2/receiver-engine.x86_64" ]]; then
			receiver_template_setup
		else
			receiver_editor_setup "$2"
		fi
		receiver_guard "$2" "$3" "${@:5}"
		receiver_evidence "$4" "$3" "$RECEIVER_LAUNCH_HASH"
		;;
	*) exit 2 ;;
	esac
fi
