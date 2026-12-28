#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
"""Print the level of the first channels of a master's frames, as they are on the wire.

  tests/output_level_on_wire.py <ifname> <channels> <frames>

One line, one number a channel: the middle one of the frames' mean absolute samples, 1.0 at
full scale. With a constant input this is the gain times the input. The middle one, because a
frame the sender filled in for a late graph is silent and says nothing about a volume."""
import os, socket, statistics, sys, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))
from facts import FACTS   # the protocol's numbers, from their one declaration (tools/facts.py)

ETYPE, ETYPE_AT = FACTS["ETHERTYPE"].to_bytes(2, "big"), FACTS["ETHERTYPE_OFF"]
AUDIO, SAMPLES, LEN = FACTS["AUDIO_OFFSET"], FACTS["SAMPLES_PER_PKT"], FACTS["FRAME_BYTES"]
WIDTH = FACTS["AUDIO_BYTES"] // SAMPLES // 3
nch, want = int(sys.argv[2]), int(sys.argv[3])


def sample(f, s, ch):
    """libreac's reac_braid_pos, read back."""
    g = AUDIO + (s * WIDTH + (ch & ~1)) * 3
    lo, mid, hi = (g + 4, g + 5, g + 2) if ch & 1 else (g + 3, g, g + 1)
    return int.from_bytes(bytes((f[lo], f[mid], f[hi])), "little", signed=True) / (1 << 23)


s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(0x0003))
s.bind((sys.argv[1], 0))
s.settimeout(0.5)
end, got = time.monotonic() + 10, [[] for _ in range(nch)]
while len(got[0]) < want and time.monotonic() < end:
    try:
        f, who = s.recvfrom(2048)
    except socket.timeout:
        continue
    if who[2] == socket.PACKET_OUTGOING or f[ETYPE_AT:ETYPE_AT + 2] != ETYPE or len(f) != LEN:
        continue
    for ch in range(nch):
        got[ch].append(sum(abs(sample(f, i, ch)) for i in range(SAMPLES)) / SAMPLES)
if len(got[0]) < want:
    sys.exit("only %d frames of a master on %s" % (len(got[0]), sys.argv[1]))
print(" ".join("%.4f" % statistics.median(c) for c in got))
