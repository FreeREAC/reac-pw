#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# THE TWO HARNESSES THAT LINK libreac: the port ear and the knock (fuzz_ear.c,
# fuzz_knock.c). Their readers are a few lines of reac-pw around libreac's classifier,
# hunt, licence and master, so libreac is compiled in from its source, instrumented like
# the harness, where fuzz/build.sh links none of it.
#
#   fuzz/build-wire.sh <libreac source tree> <harness> <output>
#
# libFuzzer, AddressSanitizer and UndefinedBehaviorSanitizer. FUZZ_CC names the compiler.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
lib=$(cd "$1" && pwd) h=$2 out=$3
cd "$ROOT"
CC=${FUZZ_CC:-clang}
case $h in
ear) srcs="src/reac_own_macs.c" ;;        # the harness includes src/reac_port_ear.c itself
knock) srcs="src/reac_knock_wire.c src/reac_wake.c" ;;
*) echo "fuzz/build-wire.sh: no harness '$h'" >&2; exit 2 ;;
esac
SPA=$(pkg-config --cflags libspa-0.2 2>/dev/null || true)
OPT="-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all"
STD="-std=c11 -D_GNU_SOURCE -Wall -Wextra -Isrc -Ifacts -Ifuzz -I$lib/include -I$lib/transport/include -I$lib/transport/src $SPA"
obj=$out.obj
rm -rf "$obj"
mkdir -p "$obj"
objs=
for s in "$lib"/src/*.c "$lib"/transport/src/*.c $srcs; do
	o=$obj/$(echo "$s" | tr / _).o
	$CC $STD -w $OPT -fsanitize=fuzzer-no-link -c "$s" -o "$o"
	objs="$objs $o"
done
# shellcheck disable=SC2086
$CC $STD $OPT -fsanitize=fuzzer "fuzz/fuzz_$h.c" $objs -lm -lpthread -o "$out"
