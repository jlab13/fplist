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
# And files with `fpl --save` / `--load`: the format by --format, the extension or the firmware, a saved file
# loaded back (--dry-run) changes nothing (ArduPilot and PX4), a hand-made file with every kind of row,
# --dry-run writes nothing, and the option conflicts.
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

# ---- --save / --load: one fake vehicle for several fpl runs ----

fake_stop() {
	[ -z "$FAKE_PID" ] || { kill "$FAKE_PID" 2>/dev/null || true; wait "$FAKE_PID" 2>/dev/null || true; }
	FAKE_PID=
}
# fake <fakevehicle options...>: a new fake vehicle over TCP, $CONN to reach it
fake() {
	fake_stop
	PORT=$((PORT + 1))
	"$FAKE" --tcp "$PORT" --count "$COUNT" "$@" >"$WORK/fake.$PORT.log" 2>&1 &
	FAKE_PID=$!
	CONN=tcp:127.0.0.1:$PORT
	sleep 0.3
}

# frun <name> <exit code> <results> <fpl options...>: fpl against $CONN, stdout to $WORK/<name>.out;
# <results> as in wrun, "" for no report (--save, --dump)
frun() {
	local name=$1 erc=$2 results=$3
	shift 3
	local rc=0 got=""
	"$FPL" --offline --timeout 30 "$@" "$CONN" >"$WORK/$name.out" 2>"$WORK/$name.err" || rc=$?
	[ -z "$results" ] || got=$(tail -n +2 "$WORK/$name.out" | cut -f4 | sort | uniq -c |
		awk '{ printf "%s%s=%s", (NR > 1 ? " " : ""), $2, $1 }')
	if [ $rc -ne "$erc" ] || ! [[ $got =~ ^$results$ ]]; then
		echo "FAIL $name: exit $rc (expected $erc), results '$got' (expected '$results'):" >&2
		sed 's/^/    /' "$WORK/$name.err" >&2
		FAILED=1
		return 0
	fi
	echo "ok   $name: exit $rc${got:+, $got}"
}

# check <name> <what> <command...>: one more check, passes when the command does
check() {
	local name=$1 what=$2
	shift 2
	if "$@"; then
		echo "ok   $name: $what"
	else
		echo "FAIL $name: $what" >&2
		FAILED=1
	fi
}

# is_mp / is_qgc <file>: all $COUNT parameters, in Mission Planner / QGroundControl format
is_mp() {
	head -1 "$1" | grep -q '^#NOTE: ' &&
		awk -v n="$COUNT" '/^#/ { next } !/^[A-Z][A-Z0-9_]*,-?[0-9.e+-]+$/ { exit 1 } { k++ } END { exit k != n }' "$1"
}
is_qgc() {
	head -1 "$1" | grep -q '^# Onboard parameters for Vehicle 1$' &&
		awk -F'\t' -v n="$COUNT" '/^#/ { next } NF != 5 || $1 != 1 || $2 != 1 || $3 !~ /^[A-Z][A-Z0-9_]*$/ ||
			$4 !~ /^-?[0-9.e+-]+$/ || $5 !~ /^[0-9]+$/ { exit 1 } { k++ } END { exit k != n }' "$1"
}

# values <dump name> <NAME=VALUE...>: the --dump has these values (compared as numbers)
values() {
	local f=$WORK/$1.out s
	shift
	for s in "$@"; do
		awk -F'\t' -v n="${s%%=*}" -v v="${s#*=}" '$1 == n { f = 1; exit !($2 + 0 == v + 0) } END { exit !f }' "$f" ||
			{ echo "    $s: $(awk -F'\t' -v n="${s%%=*}" '$1 == n { print $2 }' "$f")" >&2; return 1; }
	done
}

# how many PARAM_SETs the current fake vehicle has seen
sets_seen() { grep -c '^PARAM_SET' "$WORK/fake.$PORT.log" || true; }

# save → load round trip and the format. 3.14159274 is a float that %.7g would round to another one.
for fw in ardupilot px4; do
	if [ $fw = px4 ]; then
		fake --px4
		P=MC_ROLL_P same="unchanged=$COUNT" noext=qgc other=mp
	else
		fake
		P=AHRS_RP_P same="skipped=2 unchanged=$((COUNT - 2))" noext=mp other=qgc
	fi
	frun $fw-pi 0 "ok=1" --set $P=3.14159274
	frun $fw-save-mp 0 "" --save "$WORK/$fw.param"
	check $fw-save-mp ".param: MP ($(grep -m1 Saved "$WORK/$fw-save-mp.err" | sed 's/ to .*//'))" is_mp "$WORK/$fw.param"
	frun $fw-save-qgc 0 "" --save "$WORK/$fw.params"
	check $fw-save-qgc ".params: QGC" is_qgc "$WORK/$fw.params"
	frun $fw-save-noext 0 "" --save "$WORK/$fw"
	check $fw-save-noext "no extension: $noext" is_$noext "$WORK/$fw"
	frun $fw-save-format 0 "" --format $other --save "$WORK/$fw.other.param"
	check $fw-save-format "--format $other over .param" is_$other "$WORK/$fw.other.param"
	frun $fw-save-stdout 0 "" --save -
	check $fw-save-stdout "- to stdout: $noext" is_$noext "$WORK/$fw-save-stdout.out"
	frun $fw-roundtrip-mp 0 "$same" --dry-run --load "$WORK/$fw.param"
	frun $fw-roundtrip-qgc 0 "$same" --dry-run --load "$WORK/$fw.params"
done

# a hand-made file: changed, unchanged, not on the vehicle, invalid (fraction, out of range), skipped, a name
# twice (the last wins) and a --set over the file
fake
cat >"$WORK/hand.param" <<'END'
# hand-made
AHRS_RP_P,0.5
BATT_CAPACITY,3300
FRAME_TYPE,1
NO_SUCH_PARAM,1
FRAME_CLASS,1.5
SERIAL1_PROTOCOL,300
FORMAT_VERSION,7
SYS_NUM_RESETS,4
TEST_P0001,9
BATT_MONITOR,4
BATT_MONITOR,5
END
frun load-invalid 4 "invalid=2 ok=3 skipped=2 unchanged=2 unknown=1" --load "$WORK/hand.param" --set TEST_P0001=11
frun load-invalid-dump 0 "" --dump
check load-invalid "written, the rest as it was" values load-invalid-dump \
	AHRS_RP_P=0.5 BATT_MONITOR=5 TEST_P0001=11 FRAME_CLASS=1 SERIAL1_PROTOCOL=2 FORMAT_VERSION=120
# QGC from stdin, nothing invalid: exit 0 although a parameter is not on the vehicle; another compid: skipped
printf '# hand-made\n1\t1\tAHRS_RP_P\t0.75\t9\n1\t1\tBATT_CAPACITY\t3300\t6\n1\t1\tNO_SUCH_PARAM\t1\t6\n1\t2\tATC_RAT_RLL_P\t0.5\t9\n' \
	>"$WORK/hand.params"
frun load-unknown 0 "ok=1 skipped=1 unchanged=1 unknown=1" --load - <"$WORK/hand.params"
frun load-unknown-dump 0 "" --dump
check load-unknown "written, the other compid not" values load-unknown-dump AHRS_RP_P=0.75 ATC_RAT_RLL_P=0.135
# --dry-run: nothing written
n=$(sets_seen)
printf 'AHRS_RP_P,0.9\nBATT_CAPACITY,3300\n' >"$WORK/dry.param"
frun load-dry 0 "unchanged=1 would-change=2" --dry-run --load "$WORK/dry.param" --set ARMING_CHECK=0
frun load-dry-dump 0 "" --dump
check load-dry "the old values, no PARAM_SET" values load-dry-dump AHRS_RP_P=0.75 ARMING_CHECK=1
check load-dry "the fake vehicle saw no PARAM_SET" [ "$(sets_seen)" = "$n" ]
# gyro offsets: ArduPilot calibrates them at boot (INS_GYR_CAL 1): skipped; with INS_GYR_CAL 0 written
printf 'INS_GYROFFS_X,0.0042\n' >"$WORK/gyro.param"
frun gyro-cal 0 "skipped=1" --load "$WORK/gyro.param"
frun gyro-cal-off 0 "ok=1" --set INS_GYR_CAL=0
frun gyro-nocal 0 "ok=1" --load "$WORK/gyro.param"
# a float32 out of range would be written as inf
printf 'AHRS_GPS_GAIN,1e39\n' >"$WORK/big.param"
frun load-float-range 4 "invalid=1" --load "$WORK/big.param"
frun set-float-range 4 "invalid=1" --set AHRS_GPS_GAIN=-1e39
fake_stop

# --reboot: without metadata every write may need it. After the reboot NEW_P0000/1 appear and the file's
# values for them are written in a second pass (one more reboot); BATT_CAPACITY is set back: not-kept, exit 4
fake --appear-on-boot 2 --reset-on-boot BATT_CAPACITY --boot-time 1
printf 'AHRS_RP_P,0.4\nBATT_CAPACITY,4000\nNEW_P0000,1.5\nNEW_P0001,0.5\nNO_SUCH_PARAM,1\n' >"$WORK/reboot.param"
frun reboot 4 "not-kept=1 ok=2 unchanged=1 unknown=1" --reboot --load "$WORK/reboot.param"
frun reboot-dump 0 "" --dump
check reboot "written after the reboot, the rest kept" values reboot-dump AHRS_RP_P=0.4 NEW_P0000=1.5 STAT_BOOTCNT=3
frun reboot-unchanged 0 "unchanged=1" --reboot --set AHRS_RP_P=0.4
frun reboot-unchanged-dump 0 "" --dump
check reboot-unchanged "nothing written: no reboot" values reboot-unchanged-dump STAT_BOOTCNT=3
fake --armed
frun reboot-armed 4 "ok=1" --reboot --set AHRS_RP_P=0.45
check reboot-armed "armed: not rebooted" grep -q "armed: not rebooting" "$WORK/reboot-armed.err"
fake_stop

# found while it starts up (MAV_STATE_BOOT): the download waits for it to finish
fake --starting 2
frun starting 0 "" --save "$WORK/starting.param"
check starting "waited for the start" grep -q "starting up" "$WORK/starting.err"
fake_stop

# --reset: --save before it, --set after it; params, full (FORMAT_VERSION 0), keep-airframe (PX4 only), armed
fake --boot-time 1
frun reset-edit 0 "ok=2" --set AHRS_RP_P=0.5 --set BATT_CAPACITY=5000
frun reset 0 "ok=1" --save "$WORK/reset-pre.param" --reset --set TEST_P0001=77
check reset "the copy before it has the old values" grep -q "^AHRS_RP_P,0.5$" "$WORK/reset-pre.param"
frun reset-dump 0 "" --dump
check reset "defaults, then the --set" values reset-dump AHRS_RP_P=0.2 BATT_CAPACITY=3300 TEST_P0001=77
frun reset-full-edit 0 "ok=1" --set AHRS_RP_P=0.6
frun reset-full 0 "" --reset=full
frun reset-full-dump 0 "" --dump
check reset-full "all storage: FORMAT_VERSION written back" values reset-full-dump AHRS_RP_P=0.2 FORMAT_VERSION=120
frun reset-keep-airframe-ap 4 "" --reset=keep-airframe
fake --px4 --boot-time 1
frun reset-px4-edit 0 "ok=3" --set MC_ROLL_P=7 --set CAL_ACC0_ID=5 --set SYS_AUTOSTART=4002
frun reset-px4-keep 0 "" --reset=keep-airframe
frun reset-px4-keep-dump 0 "" --dump
check reset-px4-keep "airframe and calibration stay" values reset-px4-keep-dump MC_ROLL_P=6.5 CAL_ACC0_ID=5 SYS_AUTOSTART=4002 SYS_AUTOCONFIG=0
frun reset-px4 0 "" --reset
frun reset-px4-dump 0 "" --dump
check reset-px4 "all but the flight time" values reset-px4-dump CAL_ACC0_ID=1310988 SYS_AUTOSTART=4001
fake --armed
frun reset-armed 4 "" --reset
check reset-armed "armed: not reset" grep -q "armed: not resetting" "$WORK/reset-armed.err"
fake_stop

# the download does not complete: --load writes nothing, --save no file (exit 2)
fake --no-ftp --loss 100
n=$(sets_seen)
frun load-incomplete 2 "" --load "$WORK/hand.param"
check load-incomplete "the fake vehicle saw no PARAM_SET" [ "$(sets_seen)" = "$n" ]
frun save-incomplete 2 "" --save "$WORK/incomplete.param"
check save-incomplete "no file" [ ! -e "$WORK/incomplete.param" ]
fake_stop

# option conflicts: refused before connecting
CONN=tcp:127.0.0.1:1
frun conflict-dump-save 2 "" --dump --save "$WORK/x.param"
frun conflict-dump-load 2 "" --dump --load "$WORK/hand.param"
frun conflict-save-set 2 "" --save "$WORK/x.param" --set AHRS_RP_P=1
frun conflict-format-load 2 "" --format qgc --load "$WORK/hand.params"
frun conflict-format-bad 2 "" --format xml --save "$WORK/x.param"
frun conflict-dry-run 2 "" --dry-run --dump
frun conflict-reboot-dump 2 "" --reboot --dump
frun conflict-reboot-dry 2 "" --reboot --dry-run --load "$WORK/hand.param"
frun conflict-reset-dry 2 "" --reset --dry-run --set AHRS_RP_P=1
frun conflict-reset-dump-save 2 "" --reset --dump --save "$WORK/x.param"
frun conflict-reset-mode 2 "" --reset=everything
frun conflict-load-twice 2 "" --load "$WORK/hand.param" --load "$WORK/dry.param"
frun load-missing 1 "" --load "$WORK/no-such-file.param"
check conflicts "nothing saved" [ ! -e "$WORK/x.param" ]

[ $FAILED -eq 0 ] && echo "smoke: all passed" || { echo "smoke: FAILED" >&2; exit 1; }
