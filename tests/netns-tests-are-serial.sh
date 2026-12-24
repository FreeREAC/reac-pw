#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# EVERY NAMESPACE TEST IS IN THE `netns` SUITE, AND THE RPM RUNS THAT SUITE ONE AT A TIME.
#
# A test that mints a veth pair, a private PipeWire and a nested network namespace is not
# parallel-safe with another one doing the same: they contend for the machine's namespace
# and PipeWire startup budget, and the loser times out. That is the whole of the packaging
# flake — `meson test` defaults to one process per core, so an rpmbuild on a loaded builder
# ran a dozen of them at once and blamed the daemon.
#
# THE SUITE IS THE MECHANISM AND THIS IS ITS RATCHET: a new namespace test that forgets
# `suite : 'netns'` would rejoin the parallel pool silently, which is exactly the flake
# coming back. The scan is keyed on what a script DOES -- it invokes the namespace tool
# with its flags -- never on a hand-kept list. The pattern carries a flag so that prose
# ABOUT the tool (this comment included) is not read as a test that mints one.
#
# AND EVERY FAR END IS WAITED FOR. The child that holds it is started with
# `unshare -n ... sleep N &` and is in OUR namespace until it has split off. `nsenter` into
# it succeeds before that too, so it says nothing: a wire "moved" then stays here, and the
# box runs without it (2026-12-24, "the box on the parent was never HEARD"). The child is
# ready when it has BECOME the sleep: the namespace, and its /sys, come before that.
#
# POSITIVE CONTROL FIRST: an empty scan and a fully tagged tree look identical, so this
# refuses to pass until it has found namespace tests to check.
set -u
cd "$(dirname "$0")/.." || exit 1
MB=meson.build
SPEC=packaging/reac-pw.spec
[ -f "$MB" ] && [ -f "$SPEC" ] || { echo "FAIL: run from the reac-pw tree ($MB / $SPEC)"; exit 1; }

FAIL=0
found=0 tagged=0 ends=0
for f in tests/*.sh; do
	# THIS FILE NAMES THE PATTERN, IT DOES NOT MINT A NAMESPACE -- the one exemption, and
	# it is by path so no other script can claim it.
	[ "$f" = "tests/netns-tests-are-serial.sh" ] && continue
	grep -q 'unshare -' "$f" || continue
	found=$((found + 1))
	# The declaration block: the find_program line and the four lines under it.
	# The tag alone is not the guard: a plain `meson test` (no --num-processes 1) schedules a
	# tagged test in parallel unless the declaration also says is_parallel : false (the
	# 2026-09-17 box-declares-its-row flake). Both lines, or the test is not serial.
	if grep -A 6 "find_program('$f')" "$MB" | grep -qE "suite : ('netns'|\[.*'netns'.*\])" \
	   && grep -A 6 "find_program('$f')" "$MB" | grep -qE "is_parallel : false"; then
		tagged=$((tagged + 1))
	else
		echo "FAIL: $f mints namespaces but is not declared in the 'netns' suite —"
		echo "      add \`suite : 'netns',\` AND \`is_parallel : false,\` to its test() in $MB, or it runs in parallel"
		echo "      with the other namespace tests and flakes the rpm %check."
		FAIL=1
	fi
	far=$(grep -cE "^[[:space:]]*unshare -n .*sleep [0-9]+'? *&" "$f")
	waits=$(grep -cE 'for .*/proc/\$[A-Za-z]+/comm .* = sleep \] && break' "$f")
	ends=$((ends + far))
	[ "$far" = "$waits" ] || {
		echo "FAIL: $f starts $far far end(s) and waits for $waits of them to split off:"
		echo "      wait until /proc/PID/comm says sleep, as the other namespace tests do."
		FAIL=1; }
done

# The control: the scan must have found the namespace tests. A zero here means the scan
# broke, not that the tree is clean -- the two read identically.
[ "$found" -ge 10 ] || {
	echo "FAIL: only $found namespace test(s) found in tests/ — this scan is broken, and a"
	echo "      broken scan reports a clean tree exactly the way a clean tree does."
	FAIL=1; }
[ "$ends" -ge 10 ] || { echo "FAIL: only $ends far end(s) found in tests/ — this scan is broken"; FAIL=1; }

# AND THE PACKAGE HAS TO ACTUALLY RUN IT SERIALLY. A suite nothing passes --num-processes 1
# to is a label.
grep -q -- '--suite netns --num-processes 1' "$SPEC" || {
	echo "FAIL: $SPEC %check does not run the netns suite with --num-processes 1"; FAIL=1; }
grep -q -- '--no-suite netns' "$SPEC" || {
	echo "FAIL: $SPEC %check does not exclude the netns suite from its parallel run —"
	echo "      those tests would run twice, the second time in parallel."; FAIL=1; }

[ "$FAIL" = 0 ] && echo "OK: $tagged/$found namespace tests are in the netns suite, the rpm %check runs that suite serially, and $ends far ends are waited for"
exit $FAIL
