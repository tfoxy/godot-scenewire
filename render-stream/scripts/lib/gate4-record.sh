# shellcheck shell=bash
# run-gate4.sh --record-only (its header documents the mode). Sourced by run-gate4.sh after its
# capture functions and lib/legs.sh; never run by itself.
#
# The parent starts one child run-gate4.sh per leg group, at most RECORD_JOBS at once: lib/legs.sh
# tracks one launch per shell (CURRENT_CHILD_PID, the quiet lock), so parallel launches are
# parallel scripts. Each child leads its own process group, which the parent stops as a whole.

RECORD_JOBS=3
RECORD_LAST_LINE="run-gate4: recordings only, NOT a gate 4 result"
# Each main capture's limit: an engine that cannot start its project can hang until it.
RECORD_CAPTURE_TIMEOUT_S="${RS_GATE4_RECORD_TIMEOUT_S:-45}"
declare -a RECORD_PIDS=() # indexed by a running child's pid: its leg group
RECORD_FAILED=()
RECORD_OFF=""    # in a child: its capture that never switched on
RECORD_ENGINE="" # in a child with --editor: the engine copy inside its fixture copy

# record_home <name>: RECORD_ENV becomes a private HOME at <out>/home/<name>.
record_home() {
	local home="$OUT/home/$1"
	mkdir -p "$home"
	RECORD_ENV=(HOME="$home" XDG_CONFIG_HOME="$home/.config" XDG_DATA_HOME="$home/.local/share" XDG_CACHE_HOME="$home/.cache")
}

# --editor means --binary is another engine version, whose release template may refuse --path: it
# changes to its own executable's folder and loads the project there. So the captures start a copy
# of the engine inside the fixture copy (a symlink would be resolved back). This rewrites the
# launcher's argv, `<binary> --headless --path <fixture>`, for this child only.
record_without_path() {
	eval "record_base_$(declare -f run_headless)"
	run_headless() {
		local dir="$1" mode="$2"
		shift 3
		if [ "$1" = "$BINARY" ] && [ "${3:-}" = --path ]; then
			set -- "$4/${BINARY##*/}" --headless "${@:5}"
		fi
		record_base_run_headless "$dir" "$mode" -- "$@"
	}
}

# record_fixture <fixture dir variable> <log dir>: provisions the fonts and imports the project.
# With --editor the variable is first pointed at a private copy under <out>/projects/, which also
# gets the engine copy once imported.
record_fixture() {
	local -n fixture_dir="$1"
	local log="$2"
	local -a editor=(mise exec -- godot)
	mkdir -p "$log"
	LEG_ENV=()
	if [ -n "$EDITOR_BIN" ]; then
		local copy="$OUT/projects/$(basename "$fixture_dir")"
		mkdir -p "$copy"
		# The copy starts without what an import wrote into the checkout with its editor.
		tar -C "$fixture_dir" --exclude=./.godot --exclude='*.import' --exclude='*.uid' -cf - . | tar -C "$copy" -xf -
		fixture_dir="$copy"
		editor=("$EDITOR_BIN")
		record_home "import-$(basename "$copy")"
		LEG_ENV=("${RECORD_ENV[@]}")
	fi
	if ! bash "$SCRIPT_DIR/lib/provision-fonts.sh" "$fixture_dir" >"$log/fonts.log" 2>&1; then
		cat "$log/fonts.log" >&2
		echo "run-gate4: font provisioning failed, see $log/fonts.log" >&2
		exit 1
	fi
	run_headless "$log/fixture" none -- "${editor[@]}" --headless --path "$fixture_dir" --import
	if [ "$(cat "$log/fixture/exit-code.txt")" != "0" ]; then
		echo "run-gate4: import of $fixture_dir failed, see $log/fixture/stdout.log" >&2
		exit 1
	fi
	if [ -n "$EDITOR_BIN" ]; then
		RECORD_ENGINE="$fixture_dir/${BINARY##*/}"
		cp --reflink=auto "$BINARY" "$RECORD_ENGINE"
		record_without_path
	fi
}

# record_capture <home name> <capture folder> <capture function>: one main capture with its own HOME
# and limit. After a capture that never switched on, the group's others are skipped and say why.
record_capture() {
	local name="$1" folder="$2" capture="$3"
	if [ -n "$RECORD_OFF" ]; then
		mkdir -p "$OUT/$folder"
		echo "skipped: $RECORD_OFF never switched on" >"$OUT/$folder/skipped.txt"
		echo "run-gate4: $folder FAILED: skipped, $RECORD_OFF never switched on" >&2
		return 0
	fi
	local HEADLESS_TIMEOUT_S="$RECORD_CAPTURE_TIMEOUT_S"
	record_home "$name"
	"$capture"
	[ -e "$OUT/$folder/evidence/armed.marker" ] || RECORD_OFF="$folder"
}

# record_child <group>: that group's import and main captures. The checker judges the captures, so a
# failed capture does not stop the script.
record_child() {
	trap 'exit 130' INT
	trap 'exit 143' TERM
	case "$1" in
	g4a)
		record_fixture FIXTURE_DIR "$OUT/import"
		record_capture capture capture capture_main
		;;
	g4c)
		record_fixture LAYOUT_DIR "$OUT/layout/import"
		record_capture layout-capture layout/capture capture_layout
		record_capture layout-lcd-capture layout/lcd/capture capture_lcd
		;;
	g4d)
		record_fixture RICH_FIXTURE_DIR "$OUT/rich-import"
		record_capture rich-capture rich-capture capture_rich
		record_capture rich-underline-capture rich-underline/capture capture_rich_underline
		;;
	g4e)
		record_fixture MSDF_DIR "$OUT/msdf/import"
		record_capture msdf-capture msdf/capture capture_msdf
		;;
	g4f)
		record_fixture I18N_DIR "$OUT/i18n/import"
		record_capture i18n-capture i18n/capture capture_i18n
		;;
	*)
		echo "run-gate4: no main capture for leg group $1" >&2
		exit 2
		;;
	esac
	# Tens of MB a group, and a copy of --binary, which binary.json names.
	[ -z "$RECORD_ENGINE" ] || rm -f "$RECORD_ENGINE"
}

# record_reap: waits for a child to finish, prints its log and forgets it.
record_reap() {
	wait -n 2>/dev/null || true
	local pid group rc
	for pid in "${!RECORD_PIDS[@]}"; do
		kill -0 "$pid" 2>/dev/null && continue
		group="${RECORD_PIDS[$pid]}"
		rc=0
		wait "$pid" || rc=$?
		unset "RECORD_PIDS[$pid]"
		# An engine past its limit under strace outlives the launcher; its group ends it.
		kill -KILL -- "-$pid" 2>/dev/null || true
		cat "$OUT/record/$group.log"
		[ "$rc" = 0 ] || RECORD_FAILED+=("$group(exit $rc)")
	done
}

# Stops every child still running, with everything it started, and prints the last line.
record_cleanup() {
	local pid
	local -a members=()
	for pid in "${!RECORD_PIDS[@]}"; do
		echo "run-gate4: stopping the ${RECORD_PIDS[$pid]} recording (process group $pid)" >&2
		# Listed before the signal, while each one still shows its group.
		members+=("$pid" $(pgrep -g "$pid" || true))
		kill -TERM -- "-$pid" 2>/dev/null || true
	done
	if [ "${#members[@]}" -gt 0 ]; then
		# Time to stop by themselves; whatever is left, or started since, is killed.
		python3 "$SCRIPT_DIR/lib/wait-exit.py" 5 "${members[@]}" >/dev/null || true
	fi
	for pid in "${!RECORD_PIDS[@]}"; do
		kill -KILL -- "-$pid" 2>/dev/null || true
	done
	echo "$RECORD_LAST_LINE"
}

record_parent() {
	local rs_core="${RS_GATE4_RS_CORE_CHECK:-$EXPERIMENT_DIR/rs-core/target/release/rs-core-check}"
	trap record_cleanup EXIT
	trap 'exit 130' INT
	trap 'exit 143' TERM
	if [ ! -x "$rs_core" ]; then
		echo "run-gate4: $rs_core is not built (scripts/build-rs-core.sh --native-only)" >&2
		exit 1
	fi

	local -a child=(--extension "$EXTENSION" --binary "$BINARY" --out "$OUT" --record-only)
	if [ -n "$CALIBRATION" ]; then
		child+=(--calibration "$CALIBRATION")
	else
		child+=(--abi-table "$ABI_TABLE")
	fi
	[ -z "$EDITOR_BIN" ] || child+=(--editor "$EDITOR_BIN")

	mkdir -p "$OUT/record"
	local group
	for group in "${GROUPS_RUN[@]}"; do
		# g4b is receivers and sabotage captures of g4a's fixture: no main capture of its own.
		[ "$group" != g4b ] || continue
		while [ "${#RECORD_PIDS[@]}" -ge "$RECORD_JOBS" ]; do
			record_reap
		done
		echo "run-gate4: recording $group (log: $OUT/record/$group.log)"
		setsid bash "$SCRIPT_DIR/run-gate4.sh" "${child[@]}" --record-child "$group" >"$OUT/record/$group.log" 2>&1 &
		RECORD_PIDS[$!]="$group"
	done
	while [ "${#RECORD_PIDS[@]}" -gt 0 ]; do
		record_reap
	done

	echo "run-gate4: checking the recordings"
	cd "$REPO_ROOT"
	local rc=0
	legs_run_checker mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/check-gate4-recordings.ts" \
		--out "$OUT" --rs-core-check "$rs_core" || rc=$?
	if [ "${#RECORD_FAILED[@]}" -gt 0 ]; then
		echo "run-gate4: recording scripts failed: ${RECORD_FAILED[*]}" >&2
		[ "$rc" != 0 ] || rc=1
	fi
	return "$rc"
}
