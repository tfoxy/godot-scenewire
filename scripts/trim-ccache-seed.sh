#!/usr/bin/env bash
# Keeps a seeded compiler cache to what the seeded tree uses, so the caches saved on main stay within
# the repository's Actions cache quota (rs-setup, seed jobs only; scripts/test-trim-ccache-seed.sh).
#
#   trim-ccache-seed.sh start <state file>   before the first build: the time, and the calls so far
#   trim-ccache-seed.sh trim <state file>    after the builds: evict what was not used since `start`
#
# ccache refreshes an entry's time on a hit, so what is left is what this job's builds read or wrote.
# A job that made no cacheable call (an exact capture tree hit) keeps the restored cache whole:
# trimming it would save an empty one. The cache is the one in $CCACHE_DIR, as for the builds.
set -euo pipefail

# Added to the age so a file written in the same second as `start` is never evicted. The entries to
# drop date from an earlier job, so they are far older than this.
MARGIN_S=10

usage() {
	echo "usage: ${0##*/} start|trim <state file>" >&2
	exit 2
}

# Cacheable calls in the cache's statistics. A restored cache brings earlier jobs' counts with it.
calls() {
	ccache --print-stats | awk -F'\t' '
		$1 == "direct_cache_hit" || $1 == "preprocessed_cache_hit" || $1 == "cache_miss" { n += $2; seen++ }
		END { if (seen != 3) exit 1; print n }
	'
}

[ "$#" = 2 ] || usage
case "$1" in
start)
	before="$(calls)"
	printf '%s %s\n' "$(date +%s)" "$before" >"$2"
	;;
trim)
	read -r started before <"$2"
	now="$(calls)"
	echo "trim-ccache-seed: before"
	ccache -s
	if [ "$now" = "$before" ]; then
		echo "trim-ccache-seed: no cacheable call in this job; the cache is left as restored"
		exit 0
	fi
	ccache --evict-older-than "$(($(date +%s) - started + MARGIN_S))s"
	echo "trim-ccache-seed: after ($((now - before)) cacheable calls in this job)"
	ccache -s
	;;
*) usage ;;
esac
