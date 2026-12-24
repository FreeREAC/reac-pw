#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# packaging/reac-pw-listener.sh PUTS A LISTENER PORT'S DROP BACK ON A NETDEV THAT HAS JUST
# APPEARED. Real netdevs, real tc, real netlink, in a network namespace; the list lives in a
# temporary directory. A reboot is the same event seen from here: the netdev is new and has
# neither drop nor alias. What this cannot show is WHEN udev and systemd run the script.
set -u
SCRIPT="${1:?usage: $0 <path to reac-pw-listener.sh>}"
for t in unshare ip tc; do command -v $t >/dev/null 2>&1 || { echo "SKIP: no $t"; exit 77; }; done
unshare -r -n -m -p -f --mount-proc --map-root-user mount -t sysfs s /sys 2>/dev/null || {
	echo "SKIP: no user+net+mount namespace with a sysfs of its own"; exit 77; }
unshare -r -n -m -p -f --mount-proc --map-root-user bash -s -- "$SCRIPT" <<'INNER'
set -u
SCRIPT="$1"; T=$(mktemp -d); trap 'kill $(jobs -p) 2>/dev/null; rm -rf "$T"' EXIT
mount -t sysfs s /sys
export REACPW_LISTENER_LIST="$T/etc/listeners" REACPW_LISTENER_EVERY=0.2
FAIL=0
eq()   { [ "$2" = "$3" ] && echo "ok   $1" || { echo "FAIL $1: got '$2', wanted '$3'"; FAIL=1; }; }
run()  { sh "$SCRIPT" "$@" 2>>"$T/err"; }
plug() { ip link add "$1" type veth peer name "$1-far"; ip link set "$1-far" up; }
drop() { tc filter show dev "$1" egress 2>/dev/null | grep -c 'action drop'; }
al()   { cat /sys/class/net/"$1"/ifalias; }
list() { grep -v '^#' "$REACPW_LISTENER_LIST" 2>/dev/null | tr '\n' ';'; }
rx()   { ip -s link show dev "$1-far" | awk '/RX:/{getline; print $2; exit}'; }
wait_list() { for i in $(seq 30); do [ "$(list)" = "$1" ] && break; sleep 0.1; done; list; }
MARK=reac-pw:listener:heard:00:40:ab:c9:cc:03:14

run --apply; eq "no list, nothing to do" $? 0
plug pa; plug pb; plug pc
run --watch & sleep 0.5
ip link set pa alias "$MARK"; ip link set pb alias reac-pw:served; ip link set pc alias lab-port
eq "a marked port is listed, and only it" "$(wait_list "pa $MARK;")" "pa $MARK;"

ip link del pa; sleep 0.5
eq "unplugged: still listed" "$(list)" "pa $MARK;"
plug pa; run --apply                       # what udev runs
eq "replugged: the drop is back before the link" "$(drop pa)" 1
eq "replugged: the mark is back" "$(al pa)" "$MARK"
ip link set pa up; ping -c3 -i0.2 -W1 -I pa 192.0.2.1 >/dev/null 2>&1; sleep 2
eq "link up: frames that left (the kernel's own IPv6 ones included)" "$(rx pa)" 0
n=$(tc -s filter show dev pa egress | sed -n 's/.*dropped \([0-9]*\).*/\1/p' | head -1)
[ "${n:-0}" -gt 0 ] && echo "ok   the drop met $n frames" || { echo "FAIL nothing was dropped, so the zero says nothing"; FAIL=1; }
run --apply
eq "again: one drop" "$(drop pa)" 1
eq "again: its count kept" "$(( $(tc -s filter show dev pa egress | sed -n 's/.*dropped \([0-9]*\).*/\1/p' | head -1) >= n ))" 1
eq "the other ports are left alone" "$(drop pb)$(drop pc)$(al pb)$(al pc)" 00reac-pw:servedlab-port
ip link set pb up; sleep 2
[ "$(rx pb)" -gt 0 ] && echo "ok   the count sees frames on a port that is not a Listener" || { echo "FAIL pb sent nothing either"; FAIL=1; }

ip link set pa alias reac-pw:released
eq "released: out of the list" "$(wait_list '')" ""
tc filter del dev pa egress pref 1
ip link del pa; plug pa; run --apply
eq "released, then replugged: may send" "$(drop pa)" 0

ip link set pa alias "$MARK"; wait_list "pa $MARK;" >/dev/null; run --apply
kill %1; wait %1 2>/dev/null
run --forget pa
eq "--forget: list, drop and mark gone" "$(list)$(drop pa)$(al pa)" 0
ip link set pa alias "$MARK"
printf 'pa %s\n' "$MARK" >"$REACPW_LISTENER_LIST"; run --apply; eq "listed again" "$(drop pa)" 1
run --remove
eq "--remove: the port may send, and no list is left" "$(drop pa)$(ls "$T/etc")" 0
printf 'pd x\n../x y\n' >"$REACPW_LISTENER_LIST"; run --apply
eq "a listed port that is absent is no fault" $? 0
# A port that cannot be silenced must not read as done.
printf 'pa %s\n' "$MARK" >"$REACPW_LISTENER_LIST"
REACPW_LISTENER_TC=false run --apply; eq "no tc: a failure, not a success" $? 1
grep -q "COULD NOT SILENCE pa" "$T/err"; eq "and it names the port" $? 0
[ $FAIL = 0 ] || sed 's/^/stderr: /' "$T/err"
exit $FAIL
INNER
