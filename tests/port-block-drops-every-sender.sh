#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# THE KERNEL DROP, MEASURED AT THE FAR END OF THE WIRE (openmixer arbitration spec §2d).
# A veth pair, and four senders that are not this daemon: a raw socket on the port, a raw
# socket on a VLAN of it, the IP stack, and a raw socket that bypasses the hook. The count is
# what the PEER received.
#
#   open       no drop: every sender is counted (the positive control)
#   latch/hold each alone: 0 frames arrive, the drop's own counter rises, tx_packets is flat
#   bypass     PACKET_QDISC_BYPASS gets through, and tx_packets SAYS so: the read-back is the
#              reason a setting is never shown as silence
#   flap       the drop outlives link down/up
#   in-use     whose port it is: bare, an address on a VLAN of it, a default route, enslaved
set -u
PROBE="${1:?usage: $0 /path/to/port-block-probe}"
SKIP=77
for t in unshare ip tc; do
	command -v $t >/dev/null 2>&1 || { echo "SKIP: no $t"; exit $SKIP; }
done
unshare -r -n true 2>/dev/null || { echo "SKIP: unprivileged user+net namespaces unavailable"; exit $SKIP; }

unshare -r -n bash -s -- "$PROBE" <<'INNER'
set -u
P="$1"
FAIL=0
ok()  { echo "ok   $*"; }
bad() { echo "FAIL $*"; FAIL=1; }
eq()  { [ "$2" = "$3" ] && ok "$1: $2" || bad "$1: got '$2', wanted '$3'"; }
rx()  { ip -s -s link show dev pb1 | awk '/RX:/{getline; print $2; exit}'; }
tx()  { "$P" link pb0 | cut -d' ' -f4; }
for s in all default; do
	echo 1 > /proc/sys/net/ipv6/conf/$s/disable_ipv6 2>/dev/null
done
ip link add pb0 type veth peer name pb1 || { echo "SKIP: cannot add a veth pair here"; exit 77; }
ip link add link pb0 name pb0.14 type vlan id 14 || { echo "SKIP: no 802.1q here"; exit 77; }
ip link set pb0 up; ip link set pb1 up; ip link set pb0.14 up
ip addr add 10.98.0.1/24 dev pb0
sleep 0.3
senders() {   # everything but the bypass; prints what the peer received
	local a; a=$(rx)
	"$P" send pb0 20 >/dev/null; "$P" send pb0.14 20 >/dev/null
	ip neigh flush dev pb0 2>/dev/null
	(exec 3<>/dev/udp/10.98.0.2/9; echo x >&3) 2>/dev/null
	sleep 0.3
	echo $(( $(rx) - a ))
}
n=$(senders); [ "$n" -gt 40 ] && ok "open: $n frames arrived" || bad "open: only $n arrived, the count sees nothing"

for w in latch hold; do
	"$P" set pb0 $w on || bad "$w: could not install"
	"$P" set pb0 $w on || bad "$w: installing twice failed"
	t=$(tx)
	eq "$w: frames that arrived" "$(senders)" 0
	eq "$w: tx_packets moved by" "$(( $(tx) - t ))" 0
	set -- $("$P" read pb0 $w)
	[ "$1" = 1 ] && [ "$2" -gt 40 ] && ok "$w: in the kernel, $2 dropped" || bad "$w: read back '$*'"
	ip link set pb0 down; ip link set pb0 up; sleep 0.2
	eq "$w: after a flap, frames that arrived" "$(senders)" 0
	t=$(tx); a=$(rx)
	"$P" send pb0 5 bypass >/dev/null; sleep 0.2
	eq "$w: a bypassing sender arrives" "$(( $(rx) - a ))" 5
	eq "$w: and tx_packets says so" "$(( $(tx) - t ))" 5
	"$P" set pb0 $w off || bad "$w: could not remove"
	"$P" set pb0 $w off || bad "$w: removing twice failed"
	eq "$w: read back once removed" "$("$P" read pb0 $w)" "0 0"
done
n=$(senders); [ "$n" -gt 40 ] && ok "open again: $n frames arrived" || bad "open again: only $n arrived"

# One drop leaves with the other still standing.
"$P" set pb0 latch on; "$P" set pb0 hold on; "$P" set pb0 hold off
eq "latch alone still drops" "$(senders)" 0
"$P" set pb0 latch off

# Somebody else's filter in our place, with our handle: it is no drop, so it is not ours.
for w in "latch 1" "hold 2"; do
	set -- $w; tc filter add dev pb0 egress pref $2 handle 0x8819 matchall action pass
	"$P" set pb0 $1 off || bad "$1: a filter that is not ours is an error"
	eq "$1: somebody else's filter is left alone" \
	   "$(tc filter show dev pb0 egress pref $2 | grep -c 0x8819)" 1
	tc filter del dev pb0 egress pref $2
done

# A VLAN netdev alone: its own frames stop, the port's go on.
"$P" set pb0.14 latch on
a=$(rx); "$P" send pb0.14 9 >/dev/null; "$P" send pb0 7 >/dev/null; sleep 0.2
eq "a VLAN's own drop spares its port" "$(( $(rx) - a ))" 7
set -- $("$P" link pb0.14); eq "a VLAN names its id" "$2" 14
eq "and its port" "$1" "$(ip -o link show dev pb0 | cut -d: -f1)"
eq "a veth is not a VLAN of its peer" "$("$P" link pb0 | cut -d' ' -f1,2)" "0 0"

eq "in-use: an address on it" "$("$P" in-use pb0)" 1
ip addr flush dev pb0; eq "in-use: bare, with a VLAN of ours" "$("$P" in-use pb0)" 0
ip addr add 10.97.0.1/24 dev pb0.14; eq "in-use: an address on its VLAN" "$("$P" in-use pb0)" 1
ip addr flush dev pb0.14
ip addr add 169.254.9.9/16 scope link dev pb0; eq "in-use: link scope only" "$("$P" in-use pb0)" 0
ip route add default dev pb0; eq "in-use: a default route" "$("$P" in-use pb0)" 1
ip route del default dev pb0
ip link add pbr type bridge && ip link set pb0 master pbr && eq "in-use: enslaved" "$("$P" in-use pb0)" 1
eq "in-use: its peer is another port" "$("$P" in-use pb1)" 0
exit $FAIL
INNER
