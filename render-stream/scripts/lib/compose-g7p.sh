#!/usr/bin/env bash
# compose-g7p.sh <out> <g7-p run dir>...: assembles one evidence directory from several
# `run-gate7.sh --live --legs g7-p` runs. The runner refuses a non-empty
# --out, so a matrix run in pieces (or resumed after a cut) leaves one directory per piece; this
# links each piece's scenario directories into <out>/gate6/matrix-<kind>-w<window>/matrix/<scenario>/
# (and its provenance-input.json and bundle links, from the first piece that has them), so one
# `check-gate7.ts --live --legs g7-p --out <out>` judges them together. Nothing is copied or moved;
# a scenario named by two pieces is an error (a repeat is never silently replaced).
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/receiver-engine.sh"
receiver_template_setup
receiver_editor_setup ""
OUT="$1"
shift
for src in "$@"; do
	src="$(realpath "$src")"
	for run in "$src"/gate6/matrix-*-w[12]; do
		[ -d "$run/matrix" ] || continue
		if ! receiver_matches "$run"; then
			echo "compose-g7p: missing or stale receiver engine in $run" >&2
			exit 1
		fi
		name="$(basename "$run")"
		dest="$OUT/gate6/$name"
		mkdir -p "$dest/matrix"
		for item in "$run"/matrix/*/; do
			id="$(basename "$item")"
			case "$id" in import | report-set) continue ;; esac
			if [ -e "$dest/matrix/$id" ]; then
				echo "compose-g7p: $name/$id is in two pieces" >&2
				exit 1
			fi
			ln -s "${item%/}" "$dest/matrix/$id"
		done
		for f in provenance-input.json g7p.json; do
			[ -e "$dest/matrix/$f" ] || [ ! -e "$run/matrix/$f" ] || ln -s "$run/matrix/$f" "$dest/matrix/$f"
		done
	done
done
