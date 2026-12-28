#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# THE HOLD BELONGS TO A CARD, NOT TO A NAME. A new card is met as eth0, is held silent while
# it is listened to, and udev then gives it its real name. If the conf ignores that name, the
# card is not ours and must carry other people's traffic at once; if it does not, not one frame
# may leave before the window ends. Each case is asked of the kernel's filter list and of the
# far end's receive counter, with the whole daemon running.
set -u
BIN="${1:?usage: $0 /path/to/reac-pw}"
SKIP=77
for t in unshare nsenter ip tc pipewire pw-cli python3; do
	command -v $t >/dev/null 2>&1 || { echo "SKIP: no $t"; exit $SKIP; }
done
unshare -r -n -m -p -f --mount-proc --map-root-user true 2>/dev/null || {
	echo "SKIP: unprivileged user+net+pid namespaces unavailable"; exit $SKIP; }

unshare -r -n -m -p -f --mount-proc --map-root-user bash -s -- "$BIN" <<'INNER'
set -u
BIN="$1"
RT=$(mktemp -d)
# What this machine's /run says of an ifindex is not about the cards made here.
mount -t tmpfs t /run || { echo "SKIP: no /run of this namespace"; exit 77; }
CONF="$RT/home"; LOG="$RT/log"
mkdir -p "$CONF/.config/reac-pw"; : >"$LOG"
export XDG_RUNTIME_DIR="$RT" PIPEWIRE_RUNTIME_DIR="$RT" REAC_IFACES_ALLOW_VIRTUAL='*'
unset XDG_CONFIG_HOME
cleanup() { kill -TERM $(jobs -p) 2>/dev/null; sleep 0.3; kill -9 $(jobs -p) 2>/dev/null; rm -rf "$RT"; }
trap cleanup EXIT
FAIL=0
ok()  { echo "ok   $*"; }
bad() { echo "FAIL $*"; FAIL=1; }
eq()  { [ "$2" = "$3" ] && ok "$1: $2" || bad "$1: got '$2', wanted '$3'"; }

pipewire >"$RT/pw.log" 2>&1 &
for i in $(seq 40); do pw-cli info 0 >/dev/null 2>&1 && break; sleep 0.2; done
pw-cli info 0 >/dev/null 2>&1 || { echo "SKIP: no private PipeWire here"; exit 77; }
unshare -n sleep 900 & NSPID=$!
for i in $(seq 100); do [ "$(cat /proc/$NSPID/comm 2>/dev/null)" = sleep ] && break; sleep 0.1; done
[ "$(cat /proc/$NSPID/comm 2>/dev/null)" = sleep ] || { echo "SKIP: no nested network namespace"; exit 77; }
peer="nsenter -t $NSPID -n"

conf()  { printf '%s\n' "$@" >"$CONF/.config/reac-pw/reac-pw.conf"; }
start() { HOME="$CONF" "$BIN" >>"$LOG" 2>&1 & PID=$!; sleep 1
          kill -0 $PID 2>/dev/null || { echo "FAIL: daemon-died"; tail -5 "$LOG"; exit 1; }; }
stop()  { kill -TERM $PID; wait $PID 2>/dev/null; }
crash() { kill -9 $PID; wait $PID 2>/dev/null; }
# plug <name> <far>: a card appears under the kernel's name.
plug()  { ip link add "$1" type veth peer name "$2" && ip link set "$2" netns $NSPID &&
          $peer ip link set "$2" up; }
up()    { ip link set "$1" up; }
# As udev does it, on a card that is down.
name()  { ip link set "$1" down; ip link set "$1" name "$2"; ip link set "$2" up; }
drop()  { tc filter show dev "$1" egress 2>/dev/null | grep "pref $2 .*handle 0x8819" >/dev/null &&
          echo on || echo off; }
hold()  { drop "$1" 2; }
latch() { drop "$1" 1; }
# until <seconds> <wanted> <command...>: its answer once it is the wanted one, or at the end.
until_is() { local n=$(($1 * 10)) want=$2 got; shift 2
	for _ in $(seq $n); do got=$("$@"); [ "$got" = "$want" ] && break; sleep 0.1; done
	echo "$got"; }
# through <near> <far>: how many of another program's 20 frames reach the far end.
through() { $peer python3 -c '
import socket,sys,time
s=socket.socket(socket.AF_PACKET,socket.SOCK_RAW,socket.htons(0x88b5)); s.bind((sys.argv[1],0x88b5)); s.settimeout(1.5)
open(sys.argv[2],"w").close(); n=0
try:
    while n<20: s.recv(100); n+=1
except OSError: pass
print(n)' "$2" "$RT/ready" >"$RT/n" & local w=$!
	for _ in $(seq 50); do [ -e "$RT/ready" ] && break; sleep 0.05; done
	python3 -c '
import socket,sys
s=socket.socket(socket.AF_PACKET,socket.SOCK_RAW); s.bind((sys.argv[1],0))
for i in range(20):
    try: s.send(b"\xff"*6+b"\x02\0\0\0\0\x01"+b"\x88\xb5"+b"x"*46)
    except OSError: pass' "$1"
	wait $w; rm -f "$RT/ready"; cat "$RT/n"; }

IGNORE=('[segment uplink0]' 'ignore = yes')

echo "== RENAMED TO AN IGNORED NAME, in the window"
conf "${IGNORE[@]}"; start
plug eth0 far0; up eth0
eq "a new card is held" "$(until_is 2 on hold eth0)" on
eq "and sends nothing" "$(through eth0 far0)" 0
name eth0 uplink0
eq "renamed: the hold" "$(until_is 2 off hold uplink0)" off
eq "renamed: frames that arrive" "$(through uplink0 far0)" 20
stop
eq "after the daemon stopped: the hold" "$(hold uplink0)" off
ip link del uplink0

echo "== RENAMED TO A SERVED NAME, in the window"
start; plug eth0 far0; up eth0
eq "a new card is held" "$(until_is 2 on hold eth0)" on
name eth0 desk0
eq "renamed: the hold" "$(hold desk0)" on
eq "renamed: frames that arrive" "$(through desk0 far0)" 0
sleep 1
eq "a second later: the hold" "$(hold desk0)" on
eq "the window ended: the hold" "$(until_is 12 off hold desk0)" off

echo "== THE CONF NOW IGNORES A CARD THAT IS HELD"
ip link del desk0; plug uplink1 far0; up uplink1
eq "a new card is held" "$(until_is 2 on hold uplink1)" on
conf '[segment uplink1]' 'ignore = yes'
eq "ignored: the hold" "$(until_is 3 off hold uplink1)" off
eq "ignored: frames that arrive" "$(through uplink1 far0)" 20
stop; ip link del uplink1

echo "== A HOLD A KILLED DAEMON LEFT"
conf "${IGNORE[@]}"; start; plug eth0 far0; up eth0
eq "a new card is held" "$(until_is 2 on hold eth0)" on
crash; name eth0 uplink0
eq "nobody runs: the hold" "$(hold uplink0)" on
# Three filters that are not our hold: a drop at our place with another handle, our handle at
# our place on something that is no drop, and a Listener's latch.
other() { ip link add "$1" type veth peer name "$1p"; tc qdisc add dev "$1" clsact; }
other uplink2; tc filter add dev uplink2 egress pref 2 handle 0x1 matchall action drop
other uplink3; tc filter add dev uplink3 egress pref 2 handle 0x8819 matchall action pass
other uplink4; tc filter add dev uplink4 egress pref 1 handle 0x8819 matchall action drop
conf "${IGNORE[@]}" $'[segment uplink2]\nignore = yes' $'[segment uplink3]\nignore = yes' \
     $'[segment uplink4]\nignore = yes' $'[segment uplink2p]\nignore = yes' \
     $'[segment uplink3p]\nignore = yes' $'[segment uplink4p]\nignore = yes'
was=$(tc filter show dev uplink2 egress; tc filter show dev uplink3 egress; tc filter show dev uplink4 egress)
start
eq "the next daemon: the hold" "$(until_is 2 off hold uplink0)" off
eq "the next daemon: frames that arrive" "$(through uplink0 far0)" 20
is=$(tc filter show dev uplink2 egress; tc filter show dev uplink3 egress; tc filter show dev uplink4 egress)
[ -n "$was" ] && [ "$is" = "$was" ] && ok "the filters of others are as they were" || bad "filters of others: $is"
eq "the latch of an ignored card" "$(latch uplink4)" on
stop
is=$(tc filter show dev uplink2 egress; tc filter show dev uplink3 egress; tc filter show dev uplink4 egress)
[ "$is" = "$was" ] && ok "and after a stop" || bad "filters of others after a stop: $is"
[ $FAIL = 0 ] || tail -40 "$LOG"
exit $FAIL
INNER
