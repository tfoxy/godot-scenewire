#!/usr/bin/env bash
# rig command adapter for the machine-wide quiet scheduler. Configure this executable as
# adapters.gsw-quiet (kind = "command"); resource modes select shared/exclusive admission.
export GSW_QUIET_VIA_RIG=0
set -uo pipefail
source "$(dirname "$(realpath "${BASH_SOURCE[0]}")")/quiet.sh"

cmd="${1:-}"
[ $# -eq 0 ] || shift
case "$cmd" in
try | want | unwant)
	quiet__request_cmd "$cmd" "$@"
	;;
release)
	[ $# -eq 1 ] && [[ "$1" =~ ^[1-9][0-9]*$ ]] || exit 2
	# Never signal an arbitrary/recycled pid: only a recorded, still-live holder is a token.
	if [ -f "$QUIET_HOLDERS/$1" ]; then
		read -r hpid hticks rest <"$QUIET_HOLDERS/$1" || exit 1
		if [ "$hpid" = "$1" ] && quiet__alive "$hpid" "$hticks"; then
			QUIET__HOLDER="$hpid"
			quiet__stop_holder
			quiet__alive "$hpid" "$hticks" && exit 1
		fi
	fi
	exit 0
	;;
watch)
	[ $# -eq 0 ] || exit 2
	mkdir -p "$(dirname "$QUIET_LOCK")" "$QUIET_HOLDERS" "$QUIET_WAITERS" "$QUIET_SWAITERS" "$QUIET_TRIES" || exit 1
	printf '%s\n' "$QUIET_HOLDERS" "$(dirname "$QUIET_LOCK")" "$QUIET_WAITERS" "$QUIET_SWAITERS"
	;;
*) exit 64 ;;
esac
