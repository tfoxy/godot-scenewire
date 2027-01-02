# shellcheck shell=bash
# scratch_dir <fallback dir> <MiB>: makes a private folder for files that nobody reads after the run,
# such as staged projects with their engine, and prints its path. The folder is in /dev/shm, so in
# memory, when <MiB> fit there with 1 GiB to spare, otherwise it is <fallback dir>/.stage.XXXXXXXX.
# RS_SCRATCH_TMPDIR replaces /dev/shm, as in scratch-dir.ts.
#
# The caller removes it in its EXIT trap. Whoever queues the job counts <MiB> in its memory request.
# Evidence, logs and pictures do not belong in it.
scratch_dir() {
	local root=${RS_SCRATCH_TMPDIR:-/dev/shm} free
	if [[ -d $root && -w $root && $(findmnt -no OPTIONS -T "$root" 2>/dev/null) != *noexec* ]]; then
		free=$(df --output=avail -m "$root" 2>/dev/null | tail -1)
		if ((${free:-0} >= $2 + 1024)); then
			mktemp -d "$root/scenewire.XXXXXXXX" && return
		fi
	fi
	mktemp -d "$1/.stage.XXXXXXXX"
}
