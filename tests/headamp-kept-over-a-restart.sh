#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# WHOLE-BINARY: WITH THE SAME DAEMON RUNNING OR RESTARTED, THE SAME BOX RECEIVES THE SAME
# SCENE, AND ANOTHER BOX RECEIVES NONE OF IT.
#
#   tests/headamp-kept-over-a-restart.sh <reac-pw> <fake_box> [restart|another-box|configured|refused|lost]
#
# The head-amp values a client sets on a segment (48 V, pad, gain) were kept in memory only.
# At a restart the first establishment sends the box a COMPLETE scene, with the default for
# every cell nobody set, and after a restart nobody had set any: 48 V went off on every
# channel until the console wrote it again. They are kept, for the box they were set on: the
# channels of two boxes of one model are the same, and 48 V asked for on one of them must
# never reach the other.
#
# THE FAR END IS libreac's fake_box (an S-1608, strap 32) and the reading is of the WIRE
# (tests/headamp_on_wire.py, on the box's side of it): the head-amp records in the order they
# went out. A property of the daemon could say anything.
#
# Five parts, each on its own; with no name, all of them one after another.
#
# restart
#   RUN 1  cells set at the door, then a normal stop.
#   RUN 2  the same segment again, nothing written. The first scene carries every cell as it
#          was set, and no record for one of those cells carries another value. A channel
#          nobody set carries the defaults: that is the control, a reader that cannot see a
#          default cannot say one is absent. Then two more cells, a pause of a second and a
#          half, and SIGKILL: a crash loses the last second and no more.
#   RUN 3  the crash's cells are there. Then one cell twice, and a stop at once after the
#          second: no write is due yet, so it is the stop that stores it.
#   RUN 4  the second value is there.
# another-box
#   RUN 1  box A has 48 V, pad and gain set. It leaves, and box B of the same model takes its
#          place, under the running daemon: no record of B's scene lights a pin, and
#          reac.headamp.asserted is empty. The daemon says once that it is another box.
#          Then 48 V is set on another input of B, and the daemon stops.
#   RUN 2  a restart with box B there: its own 48 V and nothing of A's.
#   RUN 3  a restart with box A there: its values, and nothing of B's.
# configured
#   RUN 1  a configured table (--headamp) beside a stored one. A cell configured for the
#          first time since the file was written: the configured value wins. The others are
#          the stored ones. Then the configured cell is set to another value at the door.
#   RUN 2  the same configured table, unchanged: what the door set wins now.
#   RUN 3  the configured value is changed: it wins, over what the door set.
# refused
#   RUN 1  a damaged file, 2 a file of a later version, 3 a file with a gain past the travel
#          (its checksum right): each refused whole, named in the log, and the daemon starts
#          with the configured table only; 4, the control: the same hand, every value in range.
#   RUN 5  no state directory can be made: said once, and the daemon starts as without one.
#   RUN 6  REACPW_NO_HEADAMP: nothing of the file is taken, and it is not written.
#          These pin the box on a silent wire (--box): the nodes are there at once.
# lost
#   A cell travels in one frame, once, and the kernel can drop that frame. A filter on the
#   sender's link drops the frames that carry one cell, and no other.
#   RUN 1  a change whose frames are all dropped is sent again and again, and is not in
#          reac.headamp.asserted. When frames pass, the box gets it, once, and it is there.
#          A later loss of another cell does not send it a second time.
#   RUN 2  the same for a stored cell in the scene of the first establishment.
#
# ISOLATION: as tests/box-0832-enrols.sh, an unprivileged user+net+mount+pid namespace with
# its own PipeWire and its own HOME; the far end of the veth is in a nested one.
set -u
. "$(dirname "$0")/facts.sh"   # FACT_<NAME>: the protocol's numbers, from their one declaration
BIN="${1:?usage: $0 /path/to/reac-pw /path/to/fake_box [part]}"
FAKE="${2:-}"
PARTS="${3:-restart another-box configured refused lost}"
HERE=$(cd "$(dirname "$0")" && pwd)
BIN=$(readlink -f "$BIN"); [ -n "$FAKE" ] && FAKE=$(readlink -f "$FAKE")
SKIP=77

[ -n "$FAKE" ] && [ -x "$FAKE" ] || { echo "SKIP: no fake_box at '$FAKE' (libreac: make fake_box)"; exit $SKIP; }
for t in unshare nsenter ip tc pipewire pw-cli pw-dump python3; do
	command -v $t >/dev/null 2>&1 || { echo "SKIP: no $t"; exit $SKIP; }
done
unshare -r -n -m -p -f --mount-proc --map-root-user true 2>/dev/null || {
	echo "SKIP: unprivileged user+net+mount+pid namespaces unavailable"; exit $SKIP; }

OUT=$(unshare -r -n -m -p -f --mount-proc --map-root-user \
	bash -s -- "$BIN" "$FAKE" "$HERE" "$PARTS" 2>&1 <<'INNER'
set -u
mount -t sysfs sysfs /sys 2>/dev/null || { echo "SKIP: cannot mount a private sysfs"; exit 77; }
BIN="$1"; FAKE="$2"; HERE="$3"; PARTS="$4"
CONF=$(mktemp -d); RT=$(mktemp -d)
export XDG_RUNTIME_DIR="$RT" PIPEWIRE_RUNTIME_DIR="$RT"
unset STATE_DIRECTORY XDG_STATE_HOME
STATE="$CONF/.local/state/reac-pw/headamp-hk0"
cleanup() { kill -TERM $(jobs -p) 2>/dev/null; sleep 0.3; kill -9 $(jobs -p) 2>/dev/null; rm -rf "$CONF" "$RT"; }
trap cleanup EXIT

pipewire >"$RT/pw.log" 2>&1 &
for i in $(seq 40); do pw-cli info 0 >/dev/null 2>&1 && break; sleep 0.2; done
pw-cli info 0 >/dev/null 2>&1 || { echo "SKIP: no private PipeWire in this namespace"; tail -3 "$RT/pw.log"; exit 77; }

unshare -n -m bash -c 'mount -t sysfs sysfs /sys 2>/dev/null; exec sleep 900' &
NSPID=$!
in_peer="nsenter -t $NSPID -n -m"
for i in $(seq 100); do [ "$(cat /proc/$NSPID/comm 2>/dev/null)" = sleep ] && break; sleep 0.1; done
[ "$(cat /proc/$NSPID/comm 2>/dev/null)" = sleep ] || { echo "SKIP: no nested network+mount namespace for the peer end"; exit 77; }
ip link add hk0 type veth peer name hkb0 || exit 90
ip link set hkb0 netns $NSPID || exit 90
ip link set hk0 up; $in_peer ip link set hkb0 up

A=00:40:ab:c4:08:bc B=00:40:ab:06:06:06   # two S-1608

FAIL=0
fail() { echo "FAIL: $*"; FAIL=1; }

# start <run> <box address|pinned> [NAME=VALUE...] [CH:PARAM:VALUE...]: the daemon with these
# in its environment and these cells configured, and the far end or the pin.
start() {
	local run=$1 how=$2 a envs=() pin=(); shift 2
	for a in "$@"; do case "$a" in *=*) envs+=("$a") ;; *) pin+=(--headamp "$a") ;; esac; done
	LOG="$RT/$run.log" FAKEPID= SNIFF=
	if [ "$how" = pinned ]; then pin+=(--box s1608); else box "$run" "$how"; fi
	env HOME="$CONF" "${envs[@]}" "$BIN" --live hk0 --tx hk0 --mixer m5000 \
		--rate "$FACT_SAMPLE_RATE_96K" --name hk0 "${pin[@]}" >"$LOG" 2>&1 &
	PID=$!
	[ "$how" = pinned ] || established "$run" 1
	kill -0 $PID 2>/dev/null || { echo "daemon-died in $run"; tail -5 "$LOG"; exit 91; }
}
# box <run> <address>: this box on the wire, and what it is sent in $RT/<run>.wire.
box() {
	WIRE="$RT/$1.wire"
	$in_peer python3 "$HERE/headamp_on_wire.py" hkb0 60 >"$WIRE" 2>"$RT/$1.sniff" & SNIFF=$!
	$in_peer env FAKE_BOX_MAC="$2" "$FAKE" hkb0 60 s1608 >"$RT/$1.box" 2>&1 & FAKEPID=$!
}
# established <run> <n>: wait for the <n>th establishment in this daemon's log.
established() {
	local i
	for ((i = 0; i < 180; i++)); do [ "$(grep -c '[A-Z] -> ESTABLISHED' "$LOG")" -ge "$2" ] && return; sleep 0.25; done
	fail "$1: no ESTABLISHED"; tail -5 "$LOG"
}
# unplug: the box leaves, the daemon stays.
unplug() { kill $FAKEPID $SNIFF 2>/dev/null; wait $FAKEPID $SNIFF 2>/dev/null; FAKEPID= SNIFF=; }
# stop <signal>: the daemon first, then the far end.
stop() {
	kill -"$1" $PID 2>/dev/null; wait $PID 2>/dev/null
	[ -n "$FAKEPID" ] && unplug
	return 0
}
# prop <name>: this property of reac-playback. `(no node)` is not an empty table.
prop() {
	pw-dump | python3 -c '
import json, sys
for o in json.load(sys.stdin):
    p = (o.get("info") or {}).get("props") or {}
    if o.get("type") == "PipeWire:Interface:Node" and p.get("node.name", "").startswith("reac-playback"):
        print(p.get(sys.argv[1], "(missing)")); break
else: print("(no node)")' "$1"
}
# says <run> <want>: wait for the property to read exactly this; the last reading is the answer.
says() {
	local got= i
	for ((i = 0; i < 40; i++)); do got=$(prop reac.headamp.asserted); [ "$got" = "$2" ] && break; sleep 0.2; done
	echo "$1 asserted: $got"
	[ "$got" = "$2" ] || fail "$1: reac.headamp.asserted is '$got', not '$2'"
}
# door <ch.param> <value>...: one write to the door, as a console does it: once the state
# says that a write reaches a box.
door() {
	local id i kv=
	for ((i = 0; i < 60; i++)); do [ "$(prop reac.headamp.state)" = applied ] && break; sleep 0.2; done
	[ "$i" -lt 60 ] || fail "the door is $(prop reac.headamp.state), $(prop reac.headamp.refused)"
	id=$(pw-cli ls Node | awk '/^\tid/ { sub(",", "", $2); id = $2 } /node.name = "reac-playback/ { print id; exit }')
	while [ $# -gt 1 ]; do kv="$kv \"reac.headamp.$1\" $2"; shift 2; done
	pw-cli set-param "$id" Props "{ params = [$kv ] }" >/dev/null 2>&1
}
# scene <run> <ch:param=value>...: every record the box was sent for these cells carries this
# value, and there is one.
scene() {
	local run=$1 c cell; shift
	for c in "$@"; do
		cell=${c%=*}
		grep -q "^$cell=" "$WIRE" || { fail "$run: no record for $cell reached the box"; continue; }
		echo "$run wire $cell: $(grep "^$cell=" "$WIRE" | uniq -c | tr -s ' \n' ' ')"
		grep "^$cell=" "$WIRE" | grep -qvx "$c" && fail "$run: the box was sent $(grep "^$cell=" "$WIRE" | grep -vx "$c" | head -1), and $c was set"
	done
	grep -q BAD "$WIRE" && fail "$run: a head-amp record with a wrong checksum"
	return 0
}
# whole <run>: wait until the box was sent its scene to the last cell (the last input's gain),
# then a little more. The scene is 48 records, spaced.
whole() {
	local i
	for ((i = 0; i < 40; i++)); do grep -q "^47:2=" "$WIRE" && { sleep 1; return; }; sleep 0.25; done
	fail "$1: the scene did not reach its last cell"
}
# lit <run> [ch...]: 48 V went to these channels, and to no other.
lit() {
	local run=$1 got; shift
	got=$(sed -n 's/^\([0-9]*\):0=1$/\1/p' "$WIRE" | sort -un | tr '\n' ' ')
	echo "$run 48 V on the wire: ${got:-none}"
	[ "$got" = "${*:+$* }" ] || fail "$run: 48 V was sent to '$got', not to '$*'"
}
sealed() { python3 -c '
import sys, zlib
b = sys.stdin.buffer.read(); sys.stdout.buffer.write(b + b"sum %08x\n" % zlib.crc32(b))'; }
# file <line>...: the stored file, written here and not by the daemon, so the format is read
# by one more hand than the one that wrote it.
file() { mkdir -p "${STATE%/*}"; { echo "reac-pw-headamp 1"; printf '%s\n' "$@"; } | sealed >"$STATE"; }

restart() {
	start restart1 $A
	says restart1 ""
	door 35.phantom true 35.pad true 35.sens 42 36.phantom true 36.sens 0   # 0 is a gain somebody set, not a cell nobody did
	says restart1 "35:0=1,35:1=1,35:2=42,36:0=1,36:2=0"
	stop TERM

	start restart2 $A
	says restart2 "35:0=1,35:1=1,35:2=42,36:0=1,36:2=0"
	whole restart2
	scene restart2 35:0=1 35:1=1 35:2=42 36:0=1 36:2=0 37:0=0 37:1=0 37:2=32
	door 36.phantom false 40.phantom true
	says restart2 "35:0=1,35:1=1,35:2=42,36:0=0,36:2=0,40:0=1"
	sleep 1.5
	stop KILL

	start restart3 $A
	whole restart3
	scene restart3 35:0=1 35:1=1 35:2=42 36:0=0 36:2=0 40:0=1
	door 41.sens 10
	says restart3 "35:0=1,35:1=1,35:2=42,36:0=0,36:2=0,40:0=1,41:2=10"
	door 41.sens 11
	says restart3 "35:0=1,35:1=1,35:2=42,36:0=0,36:2=0,40:0=1,41:2=11"
	stop TERM

	start restart4 $A
	whole restart4
	scene restart4 35:0=1 36:2=0 41:2=11
	stop TERM
	echo "--- the file ---"; cat "$STATE"
}

another-box() {
	local n
	start other1 $A
	door 35.phantom true 35.pad true 35.sens 42
	says other1 "35:0=1,35:1=1,35:2=42"
	whole other1; lit other1 35        # the control: this reader sees 48 V go on
	unplug
	box other1b $B; established other1b 2
	whole other1b
	lit other1b
	scene other1b 35:0=0 35:1=0 35:2=32
	says other1b ""
	n=$(grep -c "head-amp: box $B is not a box these values were set on" "$LOG")
	grep "head-amp: box" "$LOG"
	[ "$n" = 1 ] || fail "other1b: another box was said $n times, not once"
	door 40.phantom true
	says other1b "40:0=1"
	stop TERM
	echo "--- the file ---"; cat "$STATE"

	start other2 $B
	whole other2; lit other2 40
	says other2 "40:0=1"
	stop TERM

	start other3 $A
	whole other3; lit other3 35
	scene other3 35:0=1 35:1=1 35:2=42 40:0=0
	says other3 "35:0=1,35:1=1,35:2=42"
	stop TERM
}

configured() {
	file "box $A 35:0=1,35:1=1,35:2=42,36:0=0" "conf "
	start conf1 $A 35:phantom:0 41:pad:1
	whole conf1
	scene conf1 35:0=0 35:1=1 35:2=42 36:0=0 41:1=1
	door 35.phantom true
	says conf1 "35:0=1,35:1=1,35:2=42,36:0=0,41:1=1"
	stop TERM

	start conf2 $A 35:phantom:0 41:pad:1
	whole conf2
	scene conf2 35:0=1 35:1=1 35:2=42 36:0=0 41:1=1
	stop TERM

	start conf3 $A 35:phantom:0 35:sens:7 41:pad:0
	whole conf3
	scene conf3 35:0=1 35:1=1 35:2=7 36:0=0 41:1=0
	stop TERM
	echo "--- the file ---"; cat "$STATE"
}

# is_refused <run> <what the log must say>: the file that is there is refused, and named.
is_refused() {
	start "$1" pinned 41:pad:1
	says "$1" "41:1=1"
	stop TERM
	grep -F "$STATE" "$LOG" | grep -q "$2" || fail "$1: the log does not name $STATE with '$2'"
	grep -q "head-amp values are stored for" "$LOG" && fail "$1: a value of a refused file is used"
	grep -F "$STATE" "$LOG" | head -2
}
refused() {
	local n
	file "box $A 40:0=1" "conf "; sed -i 's/40:0=1/40:0=0/' "$STATE"; is_refused refused1 "damaged"
	printf 'reac-pw-headamp 2\nbox %s 40:0=1\n' $A | sealed >"$STATE"; is_refused refused2 "version"
	file "box $A 40:0=1,40:2=56" "conf ";                             is_refused refused3 "out of range"
	file "box $A 40:0=1,40:2=55" "conf "
	start refused4 pinned; says refused4 ""; stop TERM
	grep "head-amp values are stored for 1 box:" "$LOG" || fail "refused4: a good file is not used"

	rm -rf "$CONF/.local/state"; : >"$CONF/.local/state"
	start refused5 pinned 41:pad:1
	says refused5 "41:1=1"
	stop TERM
	n=$(grep -c "head-amp.*state directory" "$LOG"); grep "head-amp.*state directory" "$LOG"
	[ "$n" = 1 ] || fail "refused5: a missing state directory was said $n times, not once"

	rm -f "$CONF/.local/state"; file "box $A 40:0=1" "conf "; cp "$STATE" "$RT/good"
	start refused6 pinned REACPW_NO_HEADAMP=1
	says refused6 ""
	stop TERM
	grep -q "head-amp values are stored for" "$LOG" && fail "refused6: a value is used under REACPW_NO_HEADAMP"
	cmp -s "$RT/good" "$STATE" || fail "refused6: the file was written under REACPW_NO_HEADAMP"
}

# lose <ch> <param>: from now on every frame that carries a record for this cell is dropped
# on its way out of the sender. The offsets count from the end of the Ethernet header.
lose() {
	local op=$((FACT_CTRL_BLOCK_OFF - 14)) tag=$((FACT_CTRL_BLOCK_OFF + FACT_DT1_TAG_OFF - 14))
	tc qdisc add dev hk0 clsact 2>/dev/null
	tc filter add dev hk0 egress pref 7 protocol all u32 \
		match u16 "$FACT_OP_DT1_CONTAINER" 0xffff at $op match u16 "$FACT_HEADAMP_TAG" 0xffff at $tag \
		match u16 $(($1 << 8 | $2)) 0xffff at $((tag + 2)) action drop ||
		{ echo "SKIP: tc cannot drop a frame here"; stop KILL; exit 77; }
}
# dropped <run> <n>: wait until <n> of those frames were dropped.
dropped() {
	local i got=0
	for ((i = 0; i < 100; i++)); do
		got=$(tc -s filter show dev hk0 egress | sed -n 's/.*(dropped \([0-9]*\),.*/\1/p' | head -1)
		[ "${got:-0}" -ge "$2" ] && { echo "$1: $got frames with the cell were dropped"; return; }
		sleep 0.1
	done
	fail "$1: ${got:-0} frames with the cell were dropped, not $2: it is not sent again"
}
passes() { tc filter del dev hk0 egress pref 7; }
# arrives <run> <ch:param=value>: the box is sent this record within three seconds.
arrives() {
	local i
	for ((i = 0; i < 30; i++)); do grep -qx "$2" "$WIRE" && return; sleep 0.1; done
	fail "$1: $2 was lost and never reached the box"
}

lost() {
	local n
	start lost1 $A
	whole lost1
	door 35.phantom true
	says lost1 "35:0=1"
	lose 36 0
	door 36.phantom true
	dropped lost1 3
	[ "$(prop reac.headamp.asserted)" = "35:0=1" ] || fail "lost1: '$(prop reac.headamp.asserted)' is asserted, and no frame with 36:0 left"
	grep -qx 36:0=1 "$WIRE" && fail "lost1: the filter does not drop the cell"
	passes
	arrives lost1 36:0=1
	says lost1 "35:0=1,36:0=1"
	n=$(grep -c '^3[56]:0=1' "$WIRE")
	lose 37 1; door 37.pad true; dropped lost1 1; passes
	says lost1 "35:0=1,36:0=1,37:1=1"
	arrives lost1 37:1=1
	[ "$(grep -c '^3[56]:0=1' "$WIRE")" = "$n" ] || fail "lost1: a cell the box already had was sent again"
	stop TERM

	lose 36 0
	start lost2 $A
	dropped lost2 2
	passes
	arrives lost2 36:0=1
	says lost2 "35:0=1,36:0=1,37:1=1"
	scene lost2 35:0=1 36:0=1 37:1=1 38:0=0
	stop TERM
}

for part in $PARTS; do rm -rf "$CONF/.local"; "$part"; done
echo "RESULT=$FAIL"
INNER
)
rc=$?
printf '%s\n' "$OUT"
case "$OUT" in *daemon-died*) echo "FAIL: the daemon died"; exit 1;; esac
[ $rc -eq 77 ] && exit $SKIP
[ $rc -eq 0 ] || { echo "FAIL: the namespace body ended with rc=$rc"; exit 1; }
echo "$OUT" | grep -q '^RESULT=0$' || { echo "FAIL: a box was not sent the preamp values that were set on it"; exit 1; }
echo "PASS ($PARTS): a box is sent its own scene after a restart, another box none of it, a lost cell again, and a file that cannot be trusted is refused whole"
