#!/usr/bin/env bash
# Writes to PX4 SITL with packets lost on the way, through tools/px4-sitl/lossy_proxy.py:
#
#   tools/px4-sitl/run.sh [BUILD_DIR]     (default: build)
#
# Starts px4io/px4-sitl (SIH, headless, ~100 MB; PX4_IMAGE= for another tag) with Docker
# (CONTAINER_ENGINE=podman for Podman), then writes with `fpl --set` through the proxy:
#   - write:     nothing lost;
#   - no-echo:   every echo of PARAM_SET lost: confirmed by reading back;
#   - link-drop: the link goes away for 6 s after the 4th of 12 PARAM_SETs: what PX4 took is read
#                back, what never arrived is written again;
#   - gone:      the link goes away for good: not confirmed, exit code 3 (a timeout).
# After each one `fpl --dump`, straight from PX4, checks that it has what was reported as written.
# The new values are the vehicle's + 1, so every write changes something.
#
# UDP 14550 and 14650 have to be free: no QGroundControl. Not run by CI (Docker in Docker, time).
# Kept to bash 3.2, the bash of macOS.
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
BUILD=${1:-build}
FPL=$BUILD/fpl
[ -x "$FPL" ] || { echo "$0: no $FPL: build first" >&2; exit 1; }
ENGINE=${CONTAINER_ENGINE:-docker}
command -v "$ENGINE" >/dev/null || { echo "$0: no $ENGINE" >&2; exit 1; }
IMAGE=${PX4_IMAGE:-px4io/px4-sitl:latest}
NAME=fpl-px4-sitl-$$

WORK=$(mktemp -d)
PROXY_PID=
STARTED=
FAILED=0
cleanup() {
	[ -z "$PROXY_PID" ] || kill "$PROXY_PID" 2>/dev/null || true
	[ -z "$STARTED" ] || "$ENGINE" rm -f "$NAME" >/dev/null 2>&1 || true
	if [ $FAILED -eq 0 ]; then rm -rf "$WORK"; else echo "the logs: $WORK" >&2; fi
}
trap cleanup EXIT

# no metadata: plain numbers in the TSV
export XDG_CACHE_HOME=$WORK/cache XDG_CONFIG_HOME=$WORK/config LANG=C LC_ALL=C

# Docker Desktop and OrbStack (macOS) send the MAVLink of the container to the host by themselves;
# on Linux the container needs the network of the host (docs.px4.io, the simulation quickstart).
net=()
[ "$(uname)" != Linux ] || net=(--network host)
# -t: without a terminal the pxh console of PX4 spins on its closed input
echo "starting $IMAGE..."
"$ENGINE" run -dit --rm --name "$NAME" ${net[@]+"${net[@]}"} "$IMAGE" >/dev/null
STARTED=1
if ! "$FPL" --dump --offline --timeout 90 udp:14550 >"$WORK/now.tsv" 2>"$WORK/start.err"; then
	FAILED=1
	echo "$0: no PX4 on udp:14550 (is QGroundControl running?):" >&2
	sed 's/^/    /' "$WORK/start.err" >&2
	exit 1
fi
echo "PX4: $(($(wc -l <"$WORK/now.tsv") - 1)) parameters"

# scenario <name> <exit code> <results> <proxy options> <fpl options> <parameter...>: <results> is an
# extended regex for the counts of the Result column ("ok=3"), as in tools/ci/smoke.sh
scenario() {
	local name=$1 erc=$2 results=$3 popts=$4 fopts=$5
	shift 5
	local sets=() p v
	for p in "$@"; do
		v=$(awk -F'\t' -v n="$p" '$1 == n { print $2 + 1 }' "$WORK/now.tsv")
		[ -n "$v" ] || { FAILED=1; echo "$0: PX4 has no $p" >&2; exit 1; }
		sets+=(--set "$p=$v")
	done
	# shellcheck disable=SC2086
	python3 -I "$HERE/lossy_proxy.py" $popts 2>"$WORK/$name.proxy.log" &
	PROXY_PID=$!
	sleep 0.5
	local rc=0
	# shellcheck disable=SC2086
	"$FPL" --offline $fopts "${sets[@]}" udp:14650 >"$WORK/$name.tsv" 2>"$WORK/$name.err" || rc=$?
	kill "$PROXY_PID" 2>/dev/null || true
	wait "$PROXY_PID" 2>/dev/null || true
	PROXY_PID=
	# what PX4 has now, without the proxy
	"$FPL" --dump --offline --timeout 30 udp:14550 >"$WORK/now.tsv" 2>/dev/null || { FAILED=1; echo "$0: PX4 went away" >&2; exit 1; }

	local got bad="" n want res have notes=""
	got=$(tail -n +2 "$WORK/$name.tsv" | cut -f4 | sort | uniq -c | awk '{ printf "%s%s=%s", (NR > 1 ? " " : ""), $2, $1 }')
	for p in "$@"; do
		want=$(awk -F'\t' -v n="$p" '$1 == n { print $2 }' "$WORK/$name.tsv")
		res=$(awk -F'\t' -v n="$p" '$1 == n { print $4 }' "$WORK/$name.tsv")
		have=$(awk -F'\t' -v n="$p" '$1 == n { print $2 }' "$WORK/now.tsv")
		if [[ $res == ok* ]]; then
			awk -v a="$have" -v b="$want" 'BEGIN { exit !(a != "" && a + 0 == b + 0) }' || bad="$bad $p=$have"
		elif [ "$res" = unconfirmed ]; then
			notes="$notes $p:$(awk -v a="$have" -v b="$want" 'BEGIN { print (a + 0 == b + 0 ? "written" : "not written") }')"
		fi
	done
	if [ $rc -ne "$erc" ] || ! [[ $got =~ ^$results$ ]] || [ -n "$bad" ]; then
		FAILED=1
		echo "FAIL $name: exit $rc (expected $erc), results '$got' (expected '$results'), on PX4:${bad:- ok}" >&2
		sed 's/^/    /' "$WORK/$name.err" >&2
		grep -E 'SET|READ|link|DROPPED' "$WORK/$name.proxy.log" | sed 's/^/    proxy /' >&2
	else
		echo "ok   $name: $got${notes:+ (on PX4:$notes)}"
	fi
}

TWELVE=(COM_CC_TEMP_WARN COM_DISARM_PRFLT COM_DL_LOSS_T COM_FAIL_ACT_T COM_HLDL_LOSS_T COM_OF_LOSS_T
	COM_POS_FS_EPH COM_RC_LOSS_T COM_SPOOLUP_TIME COM_THROW_SPEED MC_ACRO_P_MAX MPC_XY_VEL_MAX)

scenario write 0 "ok=3" "" "--timeout 60" MPC_XY_VEL_MAX MIS_TAKEOFF_ALT COM_DISARM_LAND
scenario no-echo 0 "ok-readback=3" "--noecho" "--timeout 60" MPC_XY_VEL_MAX MIS_TAKEOFF_ALT COM_DISARM_LAND
scenario link-drop 0 "(ok=[0-9]+ )?ok-readback=[0-9]+" "--outage-after 4 --outage 6" "--timeout 60" "${TWELVE[@]}"
scenario gone 3 "(ok=1 )?unconfirmed=[23]" "--outage-after 2 --outage 999" "--timeout 15" \
	COM_DISARM_PRFLT COM_DL_LOSS_T COM_FAIL_ACT_T

[ $FAILED -eq 0 ] && echo "px4-sitl: all passed" || { echo "px4-sitl: FAILED" >&2; exit 1; }
