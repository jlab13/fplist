#!/usr/bin/env bash
# Smoke test against tools/fakevehicle.c, no hardware and no network:
#
#   tools/ci/smoke.sh [BUILD_DIR]     (default: build)
#
# Downloads the parameters with `fpl --dump` over TCP from the fake vehicle and checks:
#   - ArduPilot over MAVFTP (param.pck), and that the values equal those of PARAM_REQUEST_LIST;
#   - the fallback to PARAM_REQUEST_LIST when the vehicle has no MAVFTP;
#   - both paths with 30% packet loss;
#   - PX4 (byte-wise encoding, PARAM_REQUEST_LIST only).
# And writes with `fpl --set`: confirmed by the echo, refused, confirmed by reading back when the echo
# is lost, and the link going away in the middle (TCP like USB, UDP like a radio), checking with a
# --dump afterwards that the vehicle has what was reported.
# Run by CI on every push; an ASan build (-DFPL_ASAN=ON) makes it a memory check too.
set -euo pipefail

BUILD=${1:-build}
FPL=$BUILD/fpl
FAKE=$BUILD/fakevehicle
[ -x "$FPL" ] && [ -x "$FAKE" ] || { echo "smoke: no $FPL or $FAKE: build first" >&2; exit 1; }

WORK=$(mktemp -d)
FAKE_PID=
cleanup() {
	[ -z "$FAKE_PID" ] || kill "$FAKE_PID" 2>/dev/null || true
	rm -rf "$WORK"
}
trap cleanup EXIT

# an empty cache and config: no metadata (and --offline: no download), no favourites
export XDG_CACHE_HOME=$WORK/cache XDG_CONFIG_HOME=$WORK/config LANG=C LC_ALL=C
COUNT=300
PORT=$((20000 + RANDOM % 20000))
FAILED=0

# run <name> <expected stderr text> <fakevehicle options...>: the TSV goes to $WORK/<name>.tsv
run() {
	local name=$1 expect=$2
	shift 2
	PORT=$((PORT + 1))
	"$FAKE" --tcp "$PORT" --count "$COUNT" "$@" >"$WORK/$name.fake.log" 2>&1 &
	FAKE_PID=$!
	sleep 0.3
	local rc=0
	"$FPL" --dump --offline --timeout 60 "tcp:127.0.0.1:$PORT" >"$WORK/$name.tsv" 2>"$WORK/$name.err" || rc=$?
	kill "$FAKE_PID" 2>/dev/null || true
	wait "$FAKE_PID" 2>/dev/null || true
	FAKE_PID=
	local rows
	rows=$(($(wc -l <"$WORK/$name.tsv") - 1)) # minus the header
	if [ $rc -ne 0 ] || [ "$rows" -ne $COUNT ] || ! grep -q "$expect" "$WORK/$name.err"; then
		echo "FAIL $name: exit $rc, $rows/$COUNT parameters, expected '$expect' in:" >&2
		sed 's/^/    /' "$WORK/$name.err" >&2
		FAILED=1
	else
		echo "ok   $name: $rows parameters ($(grep -m1 "$expect" "$WORK/$name.err"))"
	fi
}

# same <a> <b>: both downloads gave the same names and values
same() {
	if cmp -s "$WORK/$1.tsv" "$WORK/$2.tsv"; then
		echo "ok   $1 = $2"
	else
		echo "FAIL $1 != $2:" >&2
		diff "$WORK/$1.tsv" "$WORK/$2.tsv" | head -10 | sed 's/^/    /' >&2
		FAILED=1
	fi
}

# wrun <name> <tcp|udp> <exit code> <expected stderr text> <results> <fakevehicle options> <NAME=VALUE...>:
# writes with `fpl --set`; <results> is an extended regex for the counts of the Result column ("ok=3
# unchanged=1"). Then `fpl --dump` from the same fake vehicle: what was reported as written is there.
wrun() {
	local name=$1 via=$2 erc=$3 expect=$4 results=$5 fopts=$6
	shift 6
	PORT=$((PORT + 1))
	local conn sets=() timeout=60
	if [ "$via" = udp ]; then
		# shellcheck disable=SC2086
		"$FAKE" --udp "127.0.0.1:$PORT" --count "$COUNT" $fopts >"$WORK/$name.fake.log" 2>&1 &
		conn="udp:$PORT"
	else
		# shellcheck disable=SC2086
		"$FAKE" --tcp "$PORT" --count "$COUNT" $fopts >"$WORK/$name.fake.log" 2>&1 &
		conn="tcp:127.0.0.1:$PORT"
	fi
	FAKE_PID=$!
	sleep 0.3
	local s
	for s in "$@"; do sets+=(--set "$s"); done
	[ "$erc" -ne 3 ] || timeout=12 # the vehicle does not come back
	local rc=0 drc=0
	"$FPL" --offline --timeout $timeout "${sets[@]}" "$conn" >"$WORK/$name.tsv" 2>"$WORK/$name.err" || rc=$?
	[ "$erc" -eq 3 ] || "$FPL" --dump --offline --timeout 30 "$conn" >"$WORK/$name.after.tsv" 2>/dev/null || drc=$?
	kill "$FAKE_PID" 2>/dev/null || true
	wait "$FAKE_PID" 2>/dev/null || true
	FAKE_PID=
	local got bad="" n want res have
	got=$(tail -n +2 "$WORK/$name.tsv" | cut -f4 | sort | uniq -c | awk '{ printf "%s%s=%s", (NR > 1 ? " " : ""), $2, $1 }')
	for s in "$@"; do
		n=${s%%=*} want=${s#*=}
		res=$(awk -F'\t' -v n="$n" '$1 == n { print $4 }' "$WORK/$name.tsv")
		[ "$erc" -ne 3 ] && [[ $res == ok* ]] || continue
		have=$(awk -F'\t' -v n="$n" '$1 == n { print $2 }' "$WORK/$name.after.tsv")
		awk -v a="$have" -v b="$want" 'BEGIN { exit !(a != "" && a + 0 == b + 0) }' || bad="$bad $n=$have"
	done
	if [ $rc -ne "$erc" ] || [ $drc -ne 0 ] || ! [[ $got =~ ^$results$ ]] || [ -n "$bad" ] || ! grep -q "$expect" "$WORK/$name.err"; then
		echo "FAIL $name: exit $rc (expected $erc), results '$got' (expected '$results'), on the vehicle:${bad:- ok}, expected '$expect' in:" >&2
		sed 's/^/    /' "$WORK/$name.err" >&2
		FAILED=1
	else
		echo "ok   $name: $got ($(grep -m1 "$expect" "$WORK/$name.err"))"
	fi
}

SETS=()
for i in $(seq 1 3 60); do SETS+=("TEST_P$(printf %04d "$i")=$((i + 1000))"); done

run ftp "via MAVFTP"
run list "using PARAM_REQUEST_LIST" --no-ftp
run ftp-loss "via MAVFTP" --loss 30
run list-loss "using PARAM_REQUEST_LIST" --no-ftp --loss 30
run px4 "PX4" --px4
wrun write tcp 0 "Wrote 3 parameters" "ok=3 unchanged=1" "" AHRS_RP_P=0.25 BATT_CAPACITY=5000 TEST_P0001=1001 FRAME_TYPE=1
wrun write-refused tcp 4 "1 failed" "failed=1 ok=1 unknown=1" "" FORMAT_VERSION=7 AHRS_RP_P=0.3 NO_SUCH=1
wrun write-no-echo tcp 0 "2 confirmed by reading back" "ok-readback=2" "--set-noreply 1000" AHRS_RP_P=0.3 TEST_P0002=7
# the link goes away after the 3rd PARAM_SET: applied, but not answered
wrun write-usb-drop tcp 0 "Reconnected" "(ok=[0-9]+ )?ok-readback=[0-9]+" "--outage-after 3 --outage 3" "${SETS[@]}"
wrun write-radio-drop udp 0 "Reading back" "(ok=[0-9]+ )?ok-readback=[0-9]+" "--px4 --outage-after 5 --outage 6" "${SETS[@]:0:10}"
wrun write-gone udp 3 "timeout (parameter write)" "ok=1 unconfirmed=2" "--px4 --outage-after 2 --outage 999" TEST_P0001=5 TEST_P0002=6 TEST_P0003=7
same ftp list
same ftp ftp-loss
same list list-loss

[ $FAILED -eq 0 ] && echo "smoke: all passed" || { echo "smoke: FAILED" >&2; exit 1; }
