#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# A BOX OUTPUT HAS ONE VOLUME. reac-playback is a stream, so PipeWire puts its own converter
# in front of it, and that converter has a volume too. Both were applied, and a controller set
# only one of them. Here a constant level is played, the volume is set in every way a
# controller has, and the answer is read twice: the samples on the wire, and what wpctl says.
# A volume an old session stored does not come back on an output.
#
#   tests/output-volume-is-one.sh <reac-pw> <fake_box>
set -u
BIN="${1:?usage: $0 /path/to/reac-pw /path/to/fake_box}"; FAKE="${2:-}"
HERE=$(cd "$(dirname "$0")" && pwd)
BIN=$(readlink -f "$BIN"); SKIP=77
[ -n "$FAKE" ] && [ -x "$FAKE" ] || { echo "SKIP: no fake_box at '$FAKE'"; exit $SKIP; }
for t in unshare nsenter ip pipewire wireplumber wpctl pw-cli pw-cat pw-dump python3; do
	command -v $t >/dev/null 2>&1 || { echo "SKIP: no $t"; exit $SKIP; }
done
unshare -r -n -m -p -f --mount-proc --map-root-user true 2>/dev/null || {
	echo "SKIP: unprivileged user+net+pid namespaces unavailable"; exit $SKIP; }

unshare -r -n -m -p -f --mount-proc --map-root-user bash -s -- "$BIN" "$FAKE" "$HERE" <<'INNER'
set -u
BIN="$1"; FAKE="$2"; HERE="$3"
RT=$(mktemp -d); LOG="$RT/log"
# A session of its own: no file of the person who runs this is read or written.
export HOME="$RT/home" XDG_RUNTIME_DIR="$RT" PIPEWIRE_RUNTIME_DIR="$RT"
unset XDG_CONFIG_HOME XDG_STATE_HOME XDG_DATA_HOME XDG_CACHE_HOME STATE_DIRECTORY DBUS_SESSION_BUS_ADDRESS
mkdir -p "$HOME/.config/wireplumber/wireplumber.conf.d"
cat >"$HOME/.config/wireplumber/wireplumber.conf.d/50-no-hardware.conf" <<'EOF'
wireplumber.profiles = { main = {
  monitor.alsa = disabled
  monitor.alsa-midi = disabled
  monitor.libcamera = disabled
  monitor.v4l2 = disabled
  monitor.bluez = disabled
  monitor.bluez-midi = disabled
  support.reserve-device = disabled
  support.portal-permissionstore = disabled
} }
EOF
cleanup() { kill -TERM $(jobs -p) 2>/dev/null; sleep 0.3; kill -9 $(jobs -p) 2>/dev/null; rm -rf "$RT"; }
trap cleanup EXIT
FAIL=0
ok()  { echo "ok   $*"; }
bad() { echo "FAIL $*"; FAIL=1; }

pipewire >"$RT/pw.log" 2>&1 &
for i in $(seq 40); do pw-cli info 0 >/dev/null 2>&1 && break; sleep 0.2; done
pw-cli info 0 >/dev/null 2>&1 || { echo "SKIP: no private PipeWire here"; exit 77; }
wireplumber >"$RT/wp.log" 2>&1 &
unshare -n sleep 900 & NSPID=$!
for i in $(seq 100); do [ "$(cat /proc/$NSPID/comm 2>/dev/null)" = sleep ] && break; sleep 0.1; done
[ "$(cat /proc/$NSPID/comm 2>/dev/null)" = sleep ] || { echo "SKIP: no nested network namespace"; exit 77; }
peer="nsenter -t $NSPID -n"
ip link add ov0 type veth peer name ovb0 && ip link set ovb0 netns $NSPID || exit 90
ip link set ov0 up; $peer ip link set ovb0 up

# Half of full scale on eight channels, for as long as this runs.
IN=0.5
python3 - "$RT/in.wav" $IN <<'EOF'
import array, sys, wave
w = wave.open(sys.argv[1], "wb"); w.setnchannels(8); w.setsampwidth(2); w.setframerate(48000)
w.writeframes(array.array("h", [int(float(sys.argv[2]) * 32768)] * 8 * 48000 * 300).tobytes()); w.close()
EOF

node() { pw-dump | python3 -c '
import json, sys
for o in json.load(sys.stdin):
    p = (o.get("info") or {}).get("props") or {}
    if o.get("type") == "PipeWire:Interface:Node" and p.get("node.name", "").startswith("reac-playback"):
        print(o["id"], p["node.name"]); break'; }
start() {
	$peer "$FAKE" ovb0 900 s1608 >"$RT/box" 2>&1 & BOX=$!
	"$BIN" --live ov0 --tx ov0 --mixer m5000 --rate 48000 --name ov0 >"$LOG" 2>&1 & PID=$!
	local i
	for i in $(seq 120); do grep -q '[A-Z] -> ESTABLISHED' "$LOG" && [ -n "$(node)" ] && break; sleep 0.25; done
	read -r ID NAME <<<"$(node)"
	[ -n "${ID:-}" ] || { echo "FAIL: no reac-playback"; tail -5 "$LOG"; exit 1; }
	pw-cat -p --target "$NAME" --channel-map AUX0,AUX1,AUX2,AUX3,AUX4,AUX5,AUX6,AUX7 \
		-P '{ state.restore-props = false }' "$RT/in.wav" >"$RT/cat.log" 2>&1 & CAT=$!
	sleep 2.5
}
stop() { kill $CAT; kill -TERM $PID; wait $CAT $PID 2>/dev/null; kill $BOX; wait $BOX 2>/dev/null; }

# is <what> <gain of each of 8 channels, or one for all> [what wpctl says]: on the wire and read back.
is() {
	local got want=$2 i
	[[ "$want" == *" "* ]] || want="$want $want $want $want $want $want $want $want"
	for i in 1 2 3 4 5 6; do
		sleep 0.3
		got=$($peer python3 "$HERE/output_level_on_wire.py" ovb0 8 400) || { bad "$1: $got"; return; }
		python3 - $IN "$got" "$want" <<'EOF' && { ok "$1: gain $2 on the wire"; got=; break; }
import sys
i, got, want = float(sys.argv[1]), sys.argv[2].split(), sys.argv[3].split()
sys.exit(any(abs(float(g) / i - float(w)) > 0.004 for g, w in zip(got, want)))
EOF
	done
	[ -z "$got" ] || bad "$1: levels $got of an input of $IN, wanted the gains $want"
	[ -z "${3:-}" ] && return
	got=$(wpctl get-volume $ID)
	[ "$got" = "Volume: $3" ] && ok "$1: wpctl says $3" || bad "$1: wpctl says '$got', wanted $3"
}
props() { pw-cli set-param $ID Props "$1" >/dev/null; }

start
is "a new output" 1 1.00
props '{ volume: 0.125 }'
is "volume alone" 0.125 0.50
props '{ channelVolumes: [ 1.0, 0.5, 0.25, 0.125, 1.0, 0.5, 0.25, 0.0 ] }'
is "channelVolumes after a volume" "1 0.5 0.25 0.125 1 0.5 0.25 0"
props '{ volume: 0.5, channelVolumes: [ 0.125, 0.125, 0.125, 0.125, 0.125, 0.125, 0.125, 0.125 ] }'
is "both in one write: channelVolumes is the volume" 0.125 0.50
props '{ volume: 0.0041 }'
wpctl set-volume $ID 1.0
is "wpctl opens what a volume closed" 1 1.00
wpctl set-volume $ID 0.5
is "wpctl at a half" 0.125 0.50
wpctl set-mute $ID 1
is "muted" 0 "0.50 [MUTED]"
wpctl set-mute $ID 0
is "unmuted" 0.125 0.50
props '{ softVolumes: [ 0.5, 0.5, 0.5, 0.5, 0.5, 0.5, 0.5, 0.5 ] }'
is "the converter's own gain cannot be set" 0.125 0.50

# The session manager has stored that volume by now: it writes a second after a change.
sleep 2
stop
start
is "after a restart, with an old volume stored" 1 1.00
stop
exit $FAIL
INNER
