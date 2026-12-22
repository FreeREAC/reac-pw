#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# THE ROOT HALF OF THE LISTENER RUNS AFTER AN UPGRADE TOO. The spec's own scriptlets,
# expanded by rpm and run in transaction order with systemctl replaced: a fresh install, an
# upgrade from a version with no reac-pw-listener.service, and an upgrade from one that has
# it, which must leave the operator's own enable or disable alone. What this cannot show is
# rpm running them.
set -u
SPEC=${1:?usage: $0 <reac-pw.spec>}
command -v rpmspec >/dev/null 2>&1 || { echo "SKIP: no rpmspec"; exit 77; }
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mkdir -p "$T/bin" "$T/units" "$T/lib"
fail=0

# scriptlet <name>: its body, with the paths under $T
scriptlet() {
	rpmspec -P --define "_unitdir $T/units" --define "_localstatedir $T/lib" \
		--define "_libexecdir $T/none" "$SPEC" 2>"$T/err" |
		awk -v w="%$1" '/^%[a-z]/ { on = ($0 == w); next } on' |
		sed "s#/usr/lib/systemd/systemd-update-helper#$T/bin/systemd-update-helper#g" >"$T/$1.sh"
}
for s in pre post posttrans; do scriptlet $s; done
[ -s "$T/post.sh" ] || { echo "FAIL no %post: $(cat "$T/err")"; exit 1; }

# `preset` enables, `is-enabled` reads that, `start` is recorded
cat >"$T/bin/systemctl" <<'SH'
#!/bin/sh
[ "$1" = --no-reload ] && shift
verb=$1; shift
for a in "$@"; do
	case $a in
	-*) ;;
	*)	case $verb in
		preset) : >"$STATE/enabled.$a" ;;
		is-enabled) [ -e "$STATE/enabled.$a" ] || exit 1 ;;
		start) echo "$a" >>"$STATE/started" ;;
		esac ;;
	esac
done
exit 0
SH
cat >"$T/bin/systemd-update-helper" <<'SH'
#!/bin/sh
verb=$1; shift
[ "$verb" = install-system-units ] && exec systemctl --no-reload preset "$@"
exit 0
SH
chmod +x "$T/bin/"*

U=reac-pw-listener.service
# run <case> <package count> <unit before: none|disabled|enabled> <wanted: started|not>
run() {
	export STATE="$T/$1"; mkdir -p "$STATE"
	rm -rf "${T:?}/units" "${T:?}/lib"; mkdir -p "$T/units" "$T/lib"
	[ "$3" = none ] || : >"$T/units/$U"
	[ "$3" = enabled ] && : >"$STATE/enabled.$U"
	PATH="$T/bin:$PATH" sh "$T/pre.sh" "$2"
	: >"$T/units/$U"                       # the files of the new package
	PATH="$T/bin:$PATH" sh "$T/post.sh" "$2"
	PATH="$T/bin:$PATH" sh "$T/posttrans.sh" "$2" 2>/dev/null
	got=not; grep -qx "$U" "$STATE/started" 2>/dev/null && got=started
	left=$(find "$T/lib" -type f)
	if [ "$got" = "$4" ] && [ -z "$left" ]; then echo "ok   $1: $got"
	else echo "FAIL $1: $got, wanted $4${left:+; left behind $left}"; fail=1; fi
}
run fresh-install 1 none started
run upgrade-from-without 2 none started
run upgrade-enabled 2 enabled started
run upgrade-disabled-by-the-operator 2 disabled not
exit $fail
