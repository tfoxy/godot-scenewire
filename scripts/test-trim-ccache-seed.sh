#!/usr/bin/env bash
# Checks scripts/trim-ccache-seed.sh against a real ccache, in a private cache directory:
#
#   bash scripts/test-trim-ccache-seed.sh <ccache binary>
#
# Run it with each ccache the seed jobs use (Ubuntu 24.04's package, and the version rs-setup pins
# for macOS): eviction relies on how that version dates its entries.
set -euo pipefail

[ "$#" = 1 ] && [ -x "$1" ] || {
	echo "usage: ${0##*/} <ccache binary>" >&2
	exit 2
}
binary="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
trim="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/trim-ccache-seed.sh"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

# Only this cache and this binary: no CCACHE_* setting or configuration file of the caller.
for name in $(env | sed -n 's/^\(CCACHE_[A-Za-z0-9_]*\)=.*/\1/p'); do unset "$name"; done
mkdir -p "$tmp/bin" "$tmp/src"
ln -s "$binary" "$tmp/bin/ccache"
export PATH="$tmp/bin:$PATH" CCACHE_DIR="$tmp/cache" CCACHE_CONFIGPATH="$tmp/ccache.conf"
ccache --version | sed -n 1p

failures=0
check() { # check <description> <command...>
	local what="$1"
	shift
	if "$@"; then
		echo "PASS $what"
	else
		echo "FAIL $what"
		failures=$((failures + 1))
	fi
}

compile() { (cd "$tmp/src" && ccache cc -c "$1.c" -o "$1.o"); }
stat_sum() { # stat_sum <counter...>
	ccache --print-stats | awk -F'\t' -v names=" $* " 'index(names, " " $1 " ") { n += $2 } END { print n + 0 }'
}
# Compiles <name> and succeeds when ccache served it as <hit|miss>.
served() { # served <hit|miss> <name>
	local counters="cache_miss" before
	[ "$1" = hit ] && counters="direct_cache_hit preprocessed_cache_hit"
	# shellcheck disable=SC2086
	before="$(stat_sum $counters)"
	compile "$2"
	# shellcheck disable=SC2086
	[ "$(stat_sum $counters)" -eq $((before + 1)) ]
}
# Dates every file of the cache like a cache restored from an earlier job.
age_cache() { find "$CCACHE_DIR" -type f -exec touch -t 202001010000 {} +; }
cache_files() { (cd "$CCACHE_DIR" && find . -type f ! -name stats ! -name '*.lock' ! -path './tmp/*' | sort); }

for name in old hit new; do
	printf 'int %s_value(void) { return %d; }\n' "$name" "${#name}" >"$tmp/src/$name.c"
done

# An earlier seed job compiled `old` and `hit`.
compile old
compile hit
age_cache

# This job's tree still has `hit`, gained `new` and dropped `old`.
bash "$trim" start "$tmp/state"
check "the unchanged file hits the restored cache" served hit hit
check "the added file misses" served miss new
bash "$trim" trim "$tmp/state" | tee "$tmp/trim.log"
check "the entry hit in this job is kept" served hit hit
check "the entry written in this job is kept" served hit new
check "the entry this job did not use is gone" served miss old

# A job with an exact capture tree hit: statistics from earlier jobs, no call in this one.
age_cache
cache_files >"$tmp/files-before"
bash "$trim" start "$tmp/state"
bash "$trim" trim "$tmp/state" | tee "$tmp/skip.log"
cache_files >"$tmp/files-after"
check "a job with no cacheable call says so" grep -q 'no cacheable call in this job' "$tmp/skip.log"
check "a job with no cacheable call keeps every file" cmp -s "$tmp/files-before" "$tmp/files-after"
check "the untouched cache still hits" served hit hit

if [ "$failures" != 0 ]; then
	echo "test-trim-ccache-seed: FAIL ($failures failing)"
	exit 1
fi
echo "test-trim-ccache-seed: PASS"
