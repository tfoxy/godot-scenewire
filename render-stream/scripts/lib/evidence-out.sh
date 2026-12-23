#!/usr/bin/env bash
# Where a gate run writes when it was given no --out. Sourced by the runners and validate-increment.sh.
#
# The default is artifacts/render-stream/<gate>/<UTC> in the checkout. A machine can name another
# volume for runs without timing legs, for example a compressed one:
#   GSW_EVIDENCE_ROOT=DIR, or DIR as the one line of ${XDG_CONFIG_HOME:-~/.config}/godot-scenewire/evidence-root
# The variable wins, and an empty one turns the setting off. DIR must be a mount point, so an unmounted
# volume is an error instead of a run written to the folder beneath it, and it needs
# GSW_EVIDENCE_MIN_FREE_GB free (default 3). A failed check stops the run before any leg starts.
#
# A run on the volume is linked from its default path. GSW_EVIDENCE_ROUTED=1 marks it for its children:
# lib/legs.sh then treats quiet time as not approved, so no timing leg can start there, even if
# approval arrives during the run.

evidence_root() {
	if [ -n "${GSW_EVIDENCE_ROOT+set}" ]; then
		printf '%s' "$GSW_EVIDENCE_ROOT"
		return 0
	fi
	local file="${XDG_CONFIG_HOME:-${HOME:-}/.config}/godot-scenewire/evidence-root" line=""
	[ -f "$file" ] || return 0
	IFS= read -r line <"$file" || true
	printf '%s' "$line"
}

# evidence_timing <gate> [group...]: true when the selection has a leg that measures time and that leg
# would run. Without approved quiet time none does (lib/quiet.sh, "Approval").
evidence_timing() {
	local gate="$1" group timing=""
	shift
	case "$gate" in
	gate1) timing=" g1c " ;;
	gate6) timing=" g6c g6p " ;;
	gate8) timing=" g8t g8a g8id14 g8htr g8sw " ;;
	esac
	[ "${RS_SKIP_TIMING_GROUPS:-}" != 1 ] || return 1
	for group in "$@"; do
		case "$timing" in
		*" $group "*)
			(source "$(dirname "${BASH_SOURCE[0]}")/quiet.sh" && quiet_approved) >/dev/null 2>&1
			return
			;;
		esac
	done
	return 1
}

# evidence_check_root <log> <dir>: the volume is usable, or a message and exit status 2.
evidence_check_root() {
	local log="$1" root="$2" need="${GSW_EVIDENCE_MIN_FREE_GB:-3}" free
	local hint="mount or free it, pass --out DIR, or set GSW_EVIDENCE_ROOT= to write inside the checkout"
	if ! [[ "$need" =~ ^[0-9]+$ ]]; then
		echo "$log: GSW_EVIDENCE_MIN_FREE_GB must be a whole number of GB, not '$need'" >&2
		return 2
	fi
	if [[ "$root" != /* ]] || ! mountpoint -q -- "$root"; then
		echo "$log: the evidence volume is not mounted at $root; nothing was run ($hint)" >&2
		return 2
	fi
	free="$(df --output=avail -B1 -- "$root" | tail -1 | tr -d ' ')"
	if ! [[ "$free" =~ ^[0-9]+$ ]] || [ "$free" -lt $((need * 1000000000)) ]; then
		echo "$log: the evidence volume $root has $((${free:-0} / 1000000000)) GB free and a run needs $need GB; nothing was run ($hint)" >&2
		return 2
	fi
	if ! [ -w "$root" ]; then
		echo "$log: the evidence volume $root is not writable; nothing was run ($hint)" >&2
		return 2
	fi
}

# evidence_route <log> <name> <default dir>: makes the run's directory on the volume, links it from
# the default dir and sets OUT. Leaves OUT alone when no volume is configured.
evidence_route() {
	local log="$1" name="$2" link="$3" root dir
	root="$(evidence_root)"
	[ -n "$root" ] || return 0
	evidence_check_root "$log" "$root" || return 2
	dir="$root/render-stream/$name/$(basename "$link")-$(basename "$REPO_ROOT")"
	mkdir -p "$(dirname "$dir")" "$(dirname "$link")" || return 2
	mkdir "$dir" 2>/dev/null || { dir+="-$$" && mkdir "$dir"; } || return 2
	ln -s "$dir" "$link" || return 2
	OUT="$dir"
	export GSW_EVIDENCE_ROUTED=1
}

# evidence_default_out <log> <gate> [selected group...]: sets OUT for a runner that got no --out.
evidence_default_out() {
	local log="$1" gate="$2"
	shift 2
	OUT="$REPO_ROOT/artifacts/render-stream/$gate/$(date -u +%Y%m%dT%H%M%SZ)"
	evidence_timing "$gate" "$@" || evidence_route "$log" "$gate" "$OUT"
}
