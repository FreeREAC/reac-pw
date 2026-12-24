#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# THE WHOLE DAEMON, AND EVERY OTHER PROGRAM: how many frames leave a port that has a master
# on its wire. Arbitration spec §2d. Counted at the far end of a veth by the kernel's own
# receive counter, which knows nothing about who sent them, while a second program of ours
# keeps sending on the port. The answer must be 0 from the moment the link comes up, through
# a link flap, a daemon restart, a replug and a reboot; and the same count, with the same sender, must
# read frames once the operator releases the port, or the zero says nothing.
set -u
. "$(dirname "$0")/facts.sh"
U="usage: $0 /path/to/reac-pw /path/to/courtship-probe /path/to/reac-pw-listener.sh"
BIN="${1:?$U}"; CP="${2:?$U}"; ROOTHALF="${3:?$U}"
SKIP=77
for t in unshare nsenter ip tc pipewire pw-cli pw-dump python3; do
	command -v $t >/dev/null 2>&1 || { echo "SKIP: no $t"; exit $SKIP; }
done
unshare -r -n -m -p -f --mount-proc --map-root-user true 2>/dev/null || {
	echo "SKIP: unprivileged user+net+pid namespaces unavailable"; exit $SKIP; }

unshare -r -n -m -p -f --mount-proc --map-root-user bash -s -- "$BIN" "$CP" "$FACT_PKT_RATE_48K" "$ROOTHALF" <<'INNER'
set -u
BIN="$1"; CP="$2"; FPS="$3"; ROOTHALF="$4"
RT=$(mktemp -d); mkdir "$RT/sys"
mount -t sysfs sysfs "$RT/sys" 2>/dev/null || { echo "SKIP: no sysfs of this namespace"; exit 77; }
# NetworkManager's word and the root half's are read from /run: here they are this test's
# own, or a port would take on what this machine says of whatever has the same index.
mount -t tmpfs t /run || { echo "SKIP: no /run of this namespace"; exit 77; }
mkdir /run/reac-pw-listener
CONF="$RT/home"; LOG="$RT/log"
mkdir -p "$CONF/.config/reac-pw"; : >"$LOG"
export XDG_RUNTIME_DIR="$RT" PIPEWIRE_RUNTIME_DIR="$RT" REAC_IFACES_ALLOW_VIRTUAL='*'
unset XDG_CONFIG_HOME
cleanup() { kill -TERM $(jobs -p) 2>/dev/null; sleep 0.3; kill -9 $(jobs -p) 2>/dev/null; umount "$RT/sys" 2>/dev/null; rm -rf "$RT"; }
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
peer="nsenter -t $NSPID -n"
[ "$(cat /proc/$NSPID/comm 2>/dev/null)" = sleep ] || { echo "SKIP: no nested network namespace"; exit 77; }
for s in all default; do   # the far end answers nothing of its own
	$peer sh -c "echo 1 > /proc/sys/net/ipv6/conf/$s/disable_ipv6" 2>/dev/null
done
# OUR END KEEPS IPv6: its own router solicitations are part of what must not leave.

plug()   { ip link add lp0 type veth peer name far0 && ip link set far0 netns $NSPID &&
           $peer ip link set far0 up; }
rx()     { $peer ip -s link show dev far0 | awk '/RX:/{getline; print $2; exit}'; }
conf()   { printf '%s\n' "$@" >"$CONF/.config/reac-pw/reac-pw.conf"; }
start()  { HOME="$CONF" "$BIN" >>"$LOG" 2>&1 & PID=$!; sleep 1
           kill -0 $PID 2>/dev/null || { echo "FAIL: daemon-died"; tail -5 "$LOG"; exit 1; }; }
stop()   { kill -TERM $PID; wait $PID 2>/dev/null; }
master() { $peer "$CP" master "$1" 02:00:00:00:00:09 "$FPS" 600 >/dev/null 2>"$RT/m.err" & MPID=$!; }
unmaster() { kill -9 $MPID 2>/dev/null; wait $MPID 2>/dev/null; }
port()   { # port <field>: the console's read-back of lp0 (a new veth's far end is met here first, briefly)
	pw-dump | python3 -c '
import json,sys
for o in json.load(sys.stdin):
    p=(o.get("info") or {}).get("props") or {}
    if str(p.get("reac.roster"))=="1" and o["type"].endswith("Node"):
        i=next((k[:-4] for k,v in p.items() if k.startswith("reac.port.") and k.endswith(".name") and v=="lp0"),"?")
        print(p.get(i+sys.argv[1],"(absent)")); break
else: print("(no roster)")' "$1"; }
DESK=00:40:ab:c9:cc:03   # who courtship-probe's master says it is

# ANOTHER PROGRAM ON THIS MACHINE: a raw frame every 10 ms, on whatever netdev has the name.
cat >"$RT/send.py" <<'PY'
import socket,time
while True:
    try:
        s=socket.socket(socket.AF_PACKET,socket.SOCK_RAW); s.bind(("lp0",0))
        s.send(b"\xff"*6+b"\x02\0\0\0\0\x01"+b"\x88\xb5"+b"x"*46); s.close()
    except OSError: pass
    time.sleep(0.01)
PY
sender()   { python3 "$RT/send.py" & SPID=$!; }
unsender() { kill -9 $SPID; wait $SPID 2>/dev/null; }

echo "== A MASTER ON THE WIRE, untagged"
conf ''
plug || exit 90
start; sender
ip link set lp0 up; sleep 0.5; master far0; sleep 7
eq "link up: frames that left" "$(rx)" 0
eq "state" "$(port state)" listener
eq "reason" "$(port reason)" heard
eq "master" "$(port master)" "$DESK"
eq "vlan" "$(port vlan)" 0
eq "block" "$(port block)" drop
eq "sent" "$(port sent)" 0
[ "$(port dropped)" -gt 50 ] 2>/dev/null && ok "dropped: $(port dropped)" || bad "dropped: $(port dropped)"
eq "fault" "$(port fault)" none
unmaster
ip link set lp0 down; sleep 1; ip link set lp0 up; sleep 6
eq "link flap, master gone: frames that left" "$(rx)" 0
stop; sleep 1; start; sleep 6
eq "daemon restart: frames that left" "$(rx)" 0
eq "state after a restart" "$(port state)" listener
eq "master after a restart, long gone" "$(port master)" "$DESK"
ip link del lp0; sleep 1; plug; ip link set lp0 up; sleep 7
eq "replug: frames that left" "$(rx)" 0
eq "state after a replug" "$(port state)" listener
eq "sent after a replug" "$(port sent)" 0
# A REBOOT: the port is new, the daemon is not there yet, the root half is, and the other
# program sends from the first moment. Its list was written while the port was a Listener.
export REACPW_LISTENER_SYSFS="$RT/sys/class/net" REACPW_LISTENER_LIST="$RT/listeners"
REACPW_LISTENER_EVERY=1 sh "$ROOTHALF" --watch 2>"$RT/watch.log" & WPID=$!
sleep 2; kill $WPID; wait $WPID 2>/dev/null
grep -q "^lp0 reac-pw:listener:heard" "$RT/listeners" && ok "listed for the next boot" || bad "not listed: $(cat "$RT/listeners")"
stop; ip link del lp0; sleep 1; plug; sh "$ROOTHALF" --apply; ip link set lp0 up; sleep 4
eq "reboot, no daemon yet: frames that left" "$(rx)" 0
start; sleep 5
eq "reboot, daemon up: frames that left" "$(rx)" 0
eq "state after a reboot" "$(port state)" listener
eq "master after a reboot, long gone" "$(port master)" "$DESK"
# A NIC PLUGGED IN WITH THE DAEMON UP: udev's --apply and the daemon meet it in either order,
# and the daemon has never seen this port.
listed() { REACPW_LISTENER_EVERY=1 timeout 2 sh "$ROOTHALF" --watch 2>>"$RT/watch.log"
           grep -c "^lp0 reac-pw:listener:heard" "$RT/listeners"; }
for first in daemon apply; do
	stop; ip link del lp0; sleep 0.5; start; plug
	[ $first = apply ] && sh "$ROOTHALF" --apply
	ip link set lp0 up; sleep 1.5
	[ $first = daemon ] && { eq "$first first: it is listening" "$(port state)" listening; sh "$ROOTHALF" --apply; }
	sleep 7
	eq "$first first: frames that left" "$(rx)" 0
	eq "$first first: state" "$(port state)" listener
	eq "$first first: master" "$(port master)" "$DESK"
	eq "$first first: block" "$(port block)" drop
	eq "$first first: still listed" "$(listed)" 1
done
# THE READ-BACK IS A MEASUREMENT: a frame that goes round the drop is a fault.
python3 - <<'PY'
import socket
s=socket.socket(socket.AF_PACKET,socket.SOCK_RAW); s.setsockopt(263,20,1); s.bind(("lp0",0))
s.send(b"\xff"*6+b"\x02\0\0\0\0\x01"+b"\x88\xb5"+b"x"*46)
PY
sleep 2
eq "one frame round the drop: sent" "$(port sent)" 1
eq "one frame round the drop: fault" "$(port fault)" sent
port fault.text | grep -q "^1 frames\? left" && ok "text: $(port fault.text)" || bad "text: $(port fault.text)"
# THE CONTROL: the same count and the same sender, once the operator releases the port.
a=$(rx); conf '[port lp0]' 'listener = no'; sleep 7
n=$(( $(rx) - a )); [ "$n" -gt 50 ] && ok "released: $n frames left, so the count sees them" \
	|| bad "released: only $n frames left; the zeros above prove nothing"
eq "setting" "$(port setting)" free
unsender; stop; ip link del lp0; sleep 1

echo "== A MASTER ON ONE VLAN"
conf ''; plug || exit 90
$peer ip link add link far0 name far0.14 type vlan id 14; $peer ip link set far0.14 up
start; sender
ip link set lp0 up; sleep 0.5; master far0.14; sleep 7
eq "frames that left" "$(rx)" 0
eq "state" "$(port state)" listener
eq "vlan" "$(port vlan)" 14
unmaster; unsender; stop; ip link del lp0; sleep 1

echo "== SET BY THE OPERATOR, nothing on the wire"
conf '[port lp0]' 'listener = yes'; plug || exit 90
start; sender; ip link set lp0 up; sleep 8
eq "frames that left" "$(rx)" 0
eq "reason" "$(port reason)" set
unsender; stop; ip link del lp0; sleep 1

echo "== NOBODY ON THE WIRE: silent for the window, then as before"
conf ''; plug || exit 90
start; ip link set lp0 up; sleep 2.5
eq "inside the window: frames that left" "$(rx)" 0
sleep 5
n=$(rx); [ "$n" -gt 20 ] && ok "after it: $n frames left (the knock)" || bad "after it: only $n frames"
eq "state" "$(port state)" clear
stop; ip link del lp0; sleep 1

echo "== A SECOND MASTER WHERE WE ARE DRIVING"
conf '[segment lp0]' 'role = master'; plug || exit 90
start; ip link set lp0 up; sleep 6
a=$(rx); [ "$a" -gt 5000 ] && ok "driving: $a frames" || bad "not driving: $a frames"
master far0; sleep 7
a=$(rx); sleep 2; eq "after a master came: frames that left in 2 s" "$(( $(rx) - a ))" 0
eq "reason" "$(port reason)" conflict
eq "fault" "$(port fault)" second-master
port fault.text | grep -q "second master, $DESK" && ok "text: $(port fault.text)" || bad "text: $(port fault.text)"
unmaster; stop; ip link del lp0; sleep 1

# THE MACHINE'S OWN NETWORK PORT carries no drop, so here reac-pw's own silence is on its
# own: only its two EtherTypes are counted, at the far end, frame by frame.
echo "== THE MACHINE'S OWN NETWORK PORT: no drop, and reac-pw silent by itself"
cat >"$RT/count.py" <<'PY'
import socket,sys
s=socket.socket(socket.AF_PACKET,socket.SOCK_RAW,socket.htons(3)); s.bind(("far0",3))
n=0; out=open(sys.argv[1],"wb",0)
while True:
    f,a=s.recvfrom(2048)
    t=f[12:14]
    if t==b"\x81\0": t=f[16:18]
    if a[2]!=4 and t in (b"\x88\x19",b"\x88\x5f"):
        n+=1; out.seek(0); out.write(b"%d" % n)   # never truncated under a reader
PY
reac()   { local n; n=$(cat "$RT/n" 2>/dev/null); echo "${n:-0}"; }
conf ''; plug || exit 90; ip addr add 10.9.9.1/24 dev lp0
$peer python3 "$RT/count.py" "$RT/n" & CPID=$!
start; ip link set lp0 up; sleep 0.5; master far0; sleep 7
eq "REAC frames that left" "$(reac)" 0
eq "state" "$(port state)" listener
eq "block" "$(port block)" host
# A `reac-pw:` alias here would take the machine's own network off NetworkManager.
eq "alias" "$(ip -d link show lp0 | sed -n 's/.*alias //p')" ""
eq "fault" "$(port fault)" host-network
port fault.text | grep -q "own network" && ok "text: $(port fault.text)" || bad "text: $(port fault.text)"
# ITS ADDRESS GOES, as with a cable out or a lease that ended: it stays open, or DHCP could
# never bring the address back.
ip addr flush dev lp0; sleep 3
eq "address gone: block" "$(port block)" host
eq "address gone: drops" "$(tc filter show dev lp0 egress 2>/dev/null | grep -c 'action drop')" 0
eq "address gone: REAC frames that left" "$(reac)" 0
ip addr add 10.9.9.1/24 dev lp0
unmaster; conf '[port lp0]' 'listener = no' '[segment lp0]' 'role = master'; sleep 9
a=$(reac); [ "$a" -gt 5000 ] && ok "released and driving: $a REAC frames" || bad "not driving: $a frames"
conf '[segment lp0]' 'role = master'; sleep 1.5; a=$(reac); sleep 1
eq "back to auto, inside the window: REAC frames in 1 s" "$(( $(reac) - a ))" 0
sleep 5; b=$(reac); [ "$b" -gt $((a + 5000)) ] && ok "driving again" || bad "not driving again: $((b - a))"
ip link set lp0 down; sleep 1; a=$(reac); ip link set lp0 up; sleep 2
eq "link back, inside the window: REAC frames in 2 s" "$(( $(reac) - a ))" 0
sleep 5; b=$(reac); [ "$b" -gt $((a + 5000)) ] && ok "driving again" || bad "not driving again: $((b - a))"
master far0; sleep 4; a=$(reac); sleep 2
eq "a second master came: REAC frames in 2 s" "$(( $(reac) - a ))" 0
eq "reason" "$(port reason)" conflict
unmaster; kill $CPID; stop; ip link del lp0; sleep 1

echo "== NETWORKMANAGER'S, AND NO ADDRESS YET: a master is heard before the lease"
conf ''; plug || exit 90; rm -f "$RT/n"
$peer python3 "$RT/count.py" "$RT/n" & CPID=$!
mkdir -p /run/NetworkManager/devices
printf '[device]\nmanaged=true\n' >"/run/NetworkManager/devices/$(ip -o link show lp0 | cut -d: -f1)"
start; ip link set lp0 up; sleep 0.5; master far0; sleep 7
eq "state" "$(port state)" listener
eq "block" "$(port block)" host
eq "fault" "$(port fault)" host-network
eq "drops" "$(tc filter show dev lp0 egress 2>/dev/null | grep -c 'action drop')" 0
eq "REAC frames that left" "$(reac)" 0
conf '[port lp0]' 'listener = yes'; sleep 3
eq "set listener: block" "$(port block)" drop
unmaster; kill $CPID; stop
[ $FAIL = 0 ] || { echo "---- the daemon's journal"; tail -n 150 "$LOG"; }
exit $FAIL
INNER
