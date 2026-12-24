#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# WHOLE-BINARY: A SEGMENT WHOSE PORT IS DOWN COSTS NO CPU (#178).
#
# The kernel puts ENETDOWN on a packet socket whose port goes down, and on one opened while
# the port is down. epoll reports it at once and for ever, until somebody reads the socket;
# the callbacks returned without reading, because no frame was there. A box that is served and
# whose port then goes down leaves two such sockets: the one that watched beside the master,
# and the one opened to go back to listening.
#
# The CPU is the process's own (utime + stime), so a busy runner does not move it. The probe
# is shown a loop that does spin first.
#
# Skips (77) where user+net+mount+pid namespaces, PipeWire or libreac's fake_box are missing.
set -u
BIN="${1:?usage: $0 /path/to/reac-pw /path/to/fake_box}"; BIN=$(readlink -f "$BIN")
FAKE="${2:-}"
SKIP=77
[ -x "$FAKE" ] || { echo "SKIP: no fake_box (libreac-tests)"; exit $SKIP; }
for t in unshare nsenter ip pipewire pw-cli timeout; do
	command -v $t >/dev/null 2>&1 || { echo "SKIP: no $t"; exit $SKIP; }
done
unshare -r -n -m -p -f --mount-proc --map-root-user true 2>/dev/null || {
	echo "SKIP: unprivileged user+net+mount+pid namespaces unavailable"; exit $SKIP; }

unshare -r -n -m -p -f --mount-proc --map-root-user bash -s -- "$BIN" "$FAKE" <<'INNER'
set -u
export REAC_IFACES_ALLOW_VIRTUAL='*'
BIN=$1; FAKE=$2
mount -t sysfs sysfs /sys || { echo "SKIP: no private sysfs here"; exit 77; }
RT=$(mktemp -d); LOG=$RT/log; export XDG_RUNTIME_DIR=$RT PIPEWIRE_RUNTIME_DIR=$RT
trap 'kill -9 $(jobs -p) 2>/dev/null; rm -rf "$RT"' EXIT
fail() { echo "FAIL: $*"; tail -n 30 "$LOG" | cut -c1-240; exit 1; }
wait_for() {   # wait_for <pattern> <secs>
	local i
	for ((i = 0; i < $2 * 5; i++)); do grep -q "$1" "$LOG" && return 0; sleep 0.2; done
	return 1
}
HZ=$(getconf CLK_TCK)
ticks() { awk '{print $14 + $15}' "/proc/$1/stat"; }
percent() {   # percent <pid> <secs>: of one core
	local a b
	a=$(ticks "$1"); sleep "$2"; b=$(ticks "$1")
	echo $((100 * (b - a) / ($2 * HZ)))
}
quiet() {   # quiet <what> <secs>
	local p; p=$(percent $PID "$2")
	[ "$p" -le 30 ] || fail "$1: the daemon used $p % of a core"
	echo "ok   $1: $p % of a core"
}

bash -c 'while :; do :; done' & LOOP=$!
p=$(percent $LOOP 1); kill $LOOP
[ "$p" -gt 30 ] || { echo "FAIL: the probe reads $p % for a loop that spins"; exit 1; }

pipewire >"$RT/pipewire.log" 2>&1 &
for i in $(seq 50); do pw-cli info 0 >/dev/null 2>&1 && break; sleep 0.2; done
unshare -n sleep 600 & NS=$!
for i in $(seq 100); do [ "$(cat /proc/$NS/comm 2>/dev/null)" = sleep ] && break; sleep 0.1; done
[ "$(cat /proc/$NS/comm 2>/dev/null)" = sleep ] || { echo "SKIP: no nested network namespace"; exit 77; }
ip link add idle0 type veth peer name box0 || { echo "SKIP: cannot add a veth pair here"; exit 77; }
ip link set box0 netns $NS; ip link set idle0 up
nsenter -t $NS -n ip link set box0 up
HOME=$RT "$BIN" >"$LOG" 2>&1 & PID=$!
wait_for "\[idle0\] listening" 15 || fail "the port was never listened on"

nsenter -t $NS -n timeout 60 "$FAKE" box0 50 >"$RT/box.log" 2>&1 & BOX=$!
wait_for "ESTABLISHED" 30 || fail "the box was never enrolled, so nothing below would be measured"
quiet "a box is served" 2

ip link set idle0 down; kill $BOX 2>/dev/null
quiet "its port has just gone down" 2
wait_for "S_SEGMENT_DROPPED.*\[idle0\]" 40 || fail "the segment never went back to listening"
quiet "listening again on the port that is down" 3
ip link set idle0 up
quiet "the port is up and the wire is silent" 3
kill -0 $PID 2>/dev/null || fail "the daemon is gone"
INNER
