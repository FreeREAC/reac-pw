#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# WHOLE-BINARY, END TO END: THE NODE PAIR IS NAMED AFTER THE BOX, NEVER THE SEGMENT
# (trunk-VLAN spec §11, built 2026-12-03).
#
# THE DEFECT. A daemon started with no flags named a box's nodes after the interface it
# heard the box on — reac-capture.<iface> — so a box moved to another port, another VLAN,
# or heard in a different order after a reboot came back under a different node name,
# and every hand-made link and every edge a console remembered onto the old name pointed
# at nothing.
#
# THE JOB. One box (libreac's fake_box, whose MAC is fixed) is heard on interface a0, then
# leaves and is heard on a1. Both times the daemon runs with NOTHING on its command line.
#   ARM 1 (no registry): the pair is reac-capture.reac-<mac>, the same name on a0 and on
#     a1, while reac.segment names the first segment and then a1 — the segment moved, the name did not.
#     The segment reading is the proof the move happened: without it two identical names
#     would prove nothing.
#   ARM 2 (a version-3 stagebox registry naming the key "Stage L (S-1608)"): the pair is
#     reac-capture.stage-l-s-1608, read from $XDG_STATE_HOME/openmixer/stageboxes.json.
#   Every time, `inputs.node` of the box's omx.caps names the capture node that is on the
#     graph: a reader finds the box's inputs by that name, so it follows a renamed pair.
#
# ISOLATION: as tests/box-0832-enrols.sh — an unprivileged user+net+pid namespace with its
# own PipeWire on a private runtime dir, the far ends in a NESTED network namespace.
set -u
BIN="${1:?usage: $0 /path/to/reac-pw /path/to/fake_box}"
FAKE="${2:-}"
SKIP=77

[ -n "$FAKE" ] && [ -x "$FAKE" ] || { echo "SKIP: no fake_box at '$FAKE' (libreac: make fake_box)"; exit $SKIP; }
for t in unshare nsenter ip pipewire pw-cli pw-dump python3; do
	command -v $t >/dev/null 2>&1 || { echo "SKIP: no $t"; exit $SKIP; }
done
unshare -r -n -m -p -f --mount-proc --map-root-user true 2>/dev/null || {
	echo "SKIP: unprivileged user+net+mount+pid namespaces unavailable"; exit $SKIP; }

# fake_box's own MAC (libreac tools/fake_box.c BOX_MAC) and what §11 renders from it.
BOXMAC=00:40:ab:c4:08:bc
KEYNAME=reac-00-40-ab-c4-08-bc
SECS="${REACPW_BOXNAME_SECS:-12}"

run_arm() {   # run_arm <registry name or ""> <interfaces to visit...>
	unshare -r -n -m -p -f --mount-proc --map-root-user \
		bash -s -- "$BIN" "$FAKE" "$SECS" "$BOXMAC" "$@" <<'INNER'
set -u
BIN="$1"; FAKE="$2"; SECS="$3"; BOXMAC="$4"; REGNAME="$5"; shift 5
LOG=$(mktemp); CONF=$(mktemp -d); RT=$(mktemp -d); STATE=$(mktemp -d)
export XDG_RUNTIME_DIR="$RT" PIPEWIRE_RUNTIME_DIR="$RT"
cleanup() { kill -TERM $(jobs -p) 2>/dev/null; sleep 0.3; kill -9 $(jobs -p) 2>/dev/null;
            rm -rf "$LOG" "$CONF" "$RT" "$STATE"; }
trap cleanup EXIT

if [ -n "$REGNAME" ]; then
	mkdir -p "$STATE/openmixer"
	printf '{"version":3,"boxes":{"box-1":{"name":"%s","key":"reac:%s"}}}\n' \
		"$REGNAME" "$BOXMAC" >"$STATE/openmixer/stageboxes.json"
fi

pipewire >"$RT/pw.log" 2>&1 &
for i in $(seq 40); do pw-cli info 0 >/dev/null 2>&1 && break; sleep 0.2; done
pw-cli info 0 >/dev/null 2>&1 || {
	echo "SKIP: no private PipeWire in this namespace"; tail -3 "$RT/pw.log"; exit 77; }

unshare -n -m bash -c 'mount -t sysfs sysfs /sys 2>/dev/null; exec sleep 900' &
NSPID=$!
for i in $(seq 100); do [ "$(cat /proc/$NSPID/comm 2>/dev/null)" = sleep ] && break; sleep 0.1; done
[ "$(cat /proc/$NSPID/comm 2>/dev/null)" = sleep ] || {
	echo "SKIP: no nested network+mount namespace for the peer end"; exit 77; }
in_peer="nsenter -t $NSPID -n -m"
for ifc in "$@"; do
	ip link add "$ifc" type veth peer name "${ifc}b" || exit 90
	ip link set "${ifc}b" netns $NSPID || exit 90
	ip link set "$ifc" up; $in_peer ip link set "${ifc}b" up
done

# NO --name, and nothing in the conf: the names are the box's to give. The interfaces
# are listed with --live because a veth is not a segment the HEARING path will take
# (tests/virtual-is-not-a-segment.sh); the zero-flag shape is proved on real NICs.
LIVE=$(IFS=,; echo "$*")
HOME="$CONF" XDG_STATE_HOME="$STATE" "$BIN" --live "$LIVE" --tx "$1" >"$LOG" 2>&1 &
PID=$!
sleep 2
kill -0 $PID 2>/dev/null || { echo "daemon exited early"; tail -5 "$LOG"; exit 91; }

# The capture node(s) THIS daemon publishes for a box: name, segment, box MAC, and the node
# the segment's omx.caps says the box's inputs are on.
box_nodes() {
	pw-dump 2>/dev/null | python3 -c '
import json,sys
pid=int(sys.argv[1])
d=json.load(sys.stdin)
mine={o["id"] for o in d if o.get("type")=="PipeWire:Interface:Client"
      and int(o["info"]["props"].get("application.process.id",-1))==pid}
nodes=[o["info"]["props"] for o in d if o.get("type")=="PipeWire:Interface:Node"]
nodes=[p for p in nodes if int(p.get("client.id",-1)) in mine and p.get("reac.roster") is None]
caps={}
for p in nodes:
    c=p.get("omx.caps")
    if c:
        c=c if isinstance(c,dict) else json.loads(c)
        caps[p.get("reac.segment")]=c["inputs"]["node"]
for p in nodes:
    n=p.get("node.name","?")
    if not n.startswith("reac-capture"): continue
    print(n, p.get("reac.segment","(none)"), str(p.get("reac.box.mac","(none)")),
          caps.get(p.get("reac.segment"),"(none)"))
' "$PID"
}

for ifc in "$@"; do
	$in_peer "$FAKE" "${ifc}b" "$SECS" s1608 >"$RT/box-$ifc.log" 2>&1 &
	FAKEPID=$!
	got=""
	for i in $(seq $((SECS * 2))); do
		got=$(box_nodes | awk -v m="$BOXMAC" '$3 == m')
		case "$got" in ""|*"(none)") ;; *) break ;; esac   # the nodes and the document
		sleep 0.5
	done
	echo "VISIT $ifc: ${got:-NOTHING}"
	wait $FAKEPID 2>/dev/null
	# The box is gone: its nodes go with it before the next visit, so the next reading
	# is the box's ARRIVAL on the other interface and never a leftover.
	for i in $(seq 20); do
		[ -z "$(box_nodes | awk -v m="$BOXMAC" '$3 == m')" ] && break
		sleep 0.5
	done
done
echo "--- daemon ---"
grep -E "names its nodes|autodetected|box declared|REAC heard|segment" "$LOG" | tail -15
INNER
}

FAIL=0
say() { printf '%s\n' "$*"; }

# ---- ARM 1: no registry, the box visits a0 then a1 -------------------------------
A1=$(run_arm "" a0 a1 2>&1) || true
case "$A1" in *"SKIP: "*) echo "${A1##*SKIP: }" | head -1 | sed 's/^/SKIP: /'; exit $SKIP;; esac
say "$A1"
v0=$(echo "$A1" | sed -n 's/^VISIT a0: //p')
v1=$(echo "$A1" | sed -n 's/^VISIT a1: //p')
# THE INJECTION LANDED BEFORE ANY NAME IS READ: the box was on the graph both times, and
# on the segment it was put on.
# The first --live segment is the unnamed one (reac.segment `default`); what matters is
# that the two readings name two different segments.
s0=$(echo "$v0" | awk '{print $2}'); s1=$(echo "$v1" | awk '{print $2}')
[ -n "$v0" ] && [ "$v0" != NOTHING ] || { say "FAIL: the box never reached the graph on a0"; FAIL=1; }
[ "$s1" = a1 ] || { say "FAIL: the box never reached the graph on a1 ($v1)"; FAIL=1; }
[ "$s0" != "$s1" ] || { say "FAIL: both visits read segment '$s0' — the box never moved"; FAIL=1; }
n0=$(echo "$v0" | awk '{print $1}'); n1=$(echo "$v1" | awk '{print $1}')
[ "$n0" = "reac-capture.$KEYNAME" ] || { say "FAIL: on a0 the box's node is '$n0', not reac-capture.$KEYNAME"; FAIL=1; }
for v in "$v0" "$v1"; do
	[ "$(echo "$v" | awk '{print $4}')" = "$(echo "$v" | awk '{print $1}')" ] || {
		say "FAIL: omx.caps does not name the capture node that is on the graph: $v"; FAIL=1; }
done
[ "$n1" = "$n0" ] || { say "FAIL: the node name followed the interface: '$n0' on a0, '$n1' on a1"; FAIL=1; }

# ---- ARM 2: the registry names the key ------------------------------------------
A2=$(run_arm "Stage L (S-1608)" a0 2>&1) || true
case "$A2" in *"SKIP: "*) say "SKIP: the registry arm could not run"; exit $SKIP;; esac
say "$A2"
r0=$(echo "$A2" | sed -n 's/^VISIT a0: //p')
[ -n "$r0" ] && [ "$r0" != NOTHING ] || { say "FAIL (registry): the box never reached the graph"; FAIL=1; }
[ "$(echo "$r0" | awk '{print $1}')" = "reac-capture.stage-l-s-1608" ] || {
	say "FAIL (registry): the node is '$(echo "$r0" | awk '{print $1}')', not the registry's name reac-capture.stage-l-s-1608"; FAIL=1; }
[ "$(echo "$r0" | awk '{print $4}')" = "$(echo "$r0" | awk '{print $1}')" ] || {
	say "FAIL (registry): omx.caps does not name the capture node that is on the graph: $r0"; FAIL=1; }

[ "$FAIL" = 0 ] && say "PASS: the box keeps reac-capture.$KEYNAME across a0 -> a1 (reac.segment $s0 -> $s1), and a registry name renames it to reac-capture.stage-l-s-1608"
exit $FAIL
