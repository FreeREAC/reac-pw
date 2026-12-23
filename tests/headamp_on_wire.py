#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
"""Print every head-amp record on a wire, in the order it went out.

  tests/headamp_on_wire.py <ifname> <seconds>

One line a record, `<channel>:<param>=<value>` in decimal, the spelling of
reac.headamp.asserted. It reads the frames themselves (the grant's sweep and the scene the
master sends at an establishment both carry this record), so it says what a box is told and
not what the daemon says it tells. A record whose six bytes do not sum to 0x80 is printed as
`BAD`. Ends at a SIGTERM or after <seconds>, whichever comes first."""
import os, signal, socket, sys, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))
from facts import FACTS   # the protocol's numbers, from their one declaration (tools/facts.py)

ETYPE, ETYPE_AT = FACTS["ETHERTYPE"].to_bytes(2, "big"), FACTS["ETHERTYPE_OFF"]
OP, OP_AT = FACTS["OP_DT1_CONTAINER"].to_bytes(2, "big"), FACTS["CTRL_BLOCK_OFF"]
TAG, TAG_AT = FACTS["HEADAMP_TAG"].to_bytes(2, "big"), OP_AT + FACTS["DT1_TAG_OFF"]
TYPE, TYPE_AT = FACTS["TYPE_CONTROL"].to_bytes(2, "big"), FACTS["TYPED_BLOCK_OFF"]

signal.signal(signal.SIGTERM, lambda *a: sys.exit(0))
s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(0x0003))
s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 << 20)
s.bind((sys.argv[1], 0))
end = time.monotonic() + float(sys.argv[2])
s.settimeout(0.5)
while time.monotonic() < end:
    try:
        f, who = s.recvfrom(2048)
    except socket.timeout:
        continue
    if who[2] == socket.PACKET_OUTGOING or f[ETYPE_AT:ETYPE_AT + 2] != ETYPE:
        continue
    if f[TYPE_AT:TYPE_AT + 2] != TYPE or f[OP_AT:OP_AT + 2] != OP or f[TAG_AT:TAG_AT + 2] != TAG:
        continue
    r = f[TAG_AT:TAG_AT + 6]
    print("BAD" if sum(r) & 0xff != 0x80 else "%d:%d=%d" % (r[2], r[3], r[4]), flush=True)
