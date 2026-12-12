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
# Then, straight to PX4, files: `fpl --save` in both formats (.params QGC, .param Mission Planner),
# `--load --dry-run` of each finds everything unchanged (the values read back as the same float32
# and int32), `--load` of an edited copy writes just the edits, a QGC line of another component is
# skipped and a fraction for an int32 is invalid (exit 4), and `--load` of the saved file restores.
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

# --- files: --save, --load, --dry-run, straight to PX4 (no proxy) ---

# counts <tsv>: "ok=3 unchanged=960", the Result column of fpl
counts() { tail -n +2 "$1" | cut -f4 | sort | uniq -c | awk '{ printf "%s%s=%s", (NR > 1 ? " " : ""), $2, $1 }'; }
# fpl_file <name> <exit code> <results> <fpl options...>: one run, checked like a scenario
fpl_file() {
	local name=$1 erc=$2 results=$3 rc=0 got
	shift 3
	"$FPL" --offline --timeout 60 "$@" udp:14550 >"$WORK/$name.tsv" 2>"$WORK/$name.err" || rc=$?
	got=$(counts "$WORK/$name.tsv")
	if [ $rc -ne "$erc" ] || ! [[ $got =~ ^$results$ ]]; then
		FAILED=1
		echo "FAIL $name: exit $rc (expected $erc), results '$got' (expected '$results')" >&2
		grep -v -E 'unchanged$' "$WORK/$name.tsv" | head -20 | sed 's/^/    /' >&2
		sed 's/^/    /' "$WORK/$name.err" >&2
		return 1
	fi
	echo "ok   $name: $got"
}
# on_px4 <name> <parameter=value...>: PX4 has these values now (compared as numbers)
on_px4() {
	local name=$1
	shift
	"$FPL" --dump --offline --timeout 30 udp:14550 >"$WORK/now.tsv" 2>/dev/null || { FAILED=1; echo "$0: PX4 went away" >&2; exit 1; }
	local nv bad=""
	for nv in "$@"; do
		awk -F'\t' -v n="${nv%%=*}" -v w="${nv#*=}" '$1 == n { f = 1; exit !($2 + 0 == w + 0) } END { if (!f) exit 1 }' \
			"$WORK/now.tsv" || bad="$bad ${nv%%=*}=$(awk -F'\t' -v n="${nv%%=*}" '$1 == n { print $2 }' "$WORK/now.tsv")"
	done
	[ -z "$bad" ] || { FAILED=1; echo "FAIL $name: on PX4$bad, expected $*" >&2; }
}
QGC=$WORK/saved.params MP=$WORK/saved.param
if "$FPL" --offline --timeout 60 --save "$QGC" udp:14550 2>"$WORK/save.err" &&
	"$FPL" --offline --timeout 60 --save "$MP" udp:14550 2>>"$WORK/save.err"; then
	# QGC: the header, then "1 1 NAME VALUE TYPE": vehicle 1, the autopilot (1), MAV_PARAM_TYPE
	# INT32 (6) or REAL32 (9); Mission Planner: "#NOTE:", then NAME,VALUE
	bad=$(awk -F'\t' 'NR == 1 && !/^# Onboard parameters for Vehicle 1$/ { print "header: " $0 }
		!/^#/ && !(NF == 5 && $1 == 1 && $2 == 1 && ($5 == 6 || $5 == 9)) { print }' "$QGC" | head -3)
	bad=$bad$(awk -F, 'NR == 1 && !/^#NOTE: / { print "header: " $0 } !/^#/ && NF != 2 { print }' "$MP" | head -3)
	n=$(grep -c -v '^#' "$QGC")
	if [ -n "$bad" ] || [ "$n" -ne "$(grep -c -v '^#' "$MP")" ] || [ "$n" -lt 500 ]; then
		FAILED=1
		echo "FAIL save: $n parameters, bad lines:" >&2
		echo "$bad" | sed 's/^/    /' >&2
	else
		echo "ok   save: $n parameters, $(basename "$QGC") and $(basename "$MP")"
	fi
	fpl_file dry-run-qgc 0 "unchanged=$n" --load "$QGC" --dry-run || true
	fpl_file dry-run-mp 0 "unchanged=$n" --load "$MP" --dry-run || true

	# the edits: two floats, an int32 and an int32 above 2^24 (no float32 has it: byte-wise only);
	# MPC_XY_VEL_MAX goes up: below MPC_VEL_MANUAL PX4 would lower that one too
	val() { awk -F'\t' -v n="$1" '$3 == n { print $4 }' "$QGC"; }
	xy=$(awk -v v="$(val MPC_XY_VEL_MAX)" 'BEGIN { print v + (v + 0.75 <= 20 ? 0.75 : -0.75) }')
	alt=$(awk -v v="$(val MIS_TAKEOFF_ALT)" 'BEGIN { print v + 0.5 }')
	fm=$(($(val COM_FLTMODE1) == 2 ? 3 : 2))
	uuid=$(($(val COM_FLIGHT_UUID) == 16777217 ? 16777219 : 16777217))
	awk -F'\t' -v OFS='\t' -v xy="$xy" -v alt="$alt" -v fm="$fm" -v uuid="$uuid" '
		$3 == "MPC_XY_VEL_MAX" { $4 = xy } $3 == "MIS_TAKEOFF_ALT" { $4 = alt }
		$3 == "COM_FLTMODE1" { $4 = fm } $3 == "COM_FLIGHT_UUID" { $4 = uuid } { print }' "$QGC" >"$WORK/edited.params"
	fpl_file load-edited 0 "ok=4 unchanged=$((n - 4))" --load "$WORK/edited.params" &&
		on_px4 load-edited "MPC_XY_VEL_MAX=$xy" "MIS_TAKEOFF_ALT=$alt" "COM_FLTMODE1=$fm" "COM_FLIGHT_UUID=$uuid"

	# another component (a camera, 100) is not the autopilot's; 2.5 is no int32: nothing written
	printf '1\t100\tMIS_TAKEOFF_ALT\t%s\t9\n1\t1\tCOM_FLTMODE1\t2.5\t6\n' "$(val MIS_TAKEOFF_ALT)" >"$WORK/bad.params"
	fpl_file load-bad 4 "invalid=1 skipped=1" --load "$WORK/bad.params" &&
		on_px4 load-bad "MIS_TAKEOFF_ALT=$alt" "COM_FLTMODE1=$fm"

	# back as saved, then the Mission Planner file agrees
	fpl_file restore 0 "ok=4 unchanged=$((n - 4))" --load "$QGC" &&
		on_px4 restore "MPC_XY_VEL_MAX=$(val MPC_XY_VEL_MAX)" "MIS_TAKEOFF_ALT=$(val MIS_TAKEOFF_ALT)" \
			"COM_FLTMODE1=$(val COM_FLTMODE1)" "COM_FLIGHT_UUID=$(val COM_FLIGHT_UUID)"
	fpl_file restored-mp 0 "unchanged=$n" --load "$MP" --dry-run || true
else
	FAILED=1
	echo "FAIL save:" >&2
	sed 's/^/    /' "$WORK/save.err" >&2
fi

[ $FAILED -eq 0 ] && echo "px4-sitl: all passed" || { echo "px4-sitl: FAILED" >&2; exit 1; }
