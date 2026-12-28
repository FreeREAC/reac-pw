<!--
SPDX-License-Identifier: GPL-3.0-or-later
Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
-->
# Node properties and params — the graph vocabulary

reac-pw's whole control surface is its PipeWire nodes. There is no control socket, no D-Bus
name and no CLI: a client **reads** node properties and **writes** node params, and the only
gate is PipeWire session access — reac-pw runs as a user unit on the operator's socket, so
any client of that session reaches it and nothing else reaches it at all.

Two nodes per segment:

| node | what it is |
|---|---|
| `reac-playback[.<name>]` | `Audio/Sink` — the MASTER role's door. It carries the write params and the head-amp answer, and it exists only where reac-pw can send. |
| `reac-capture[.<name>]` | `Audio/Source` — the decoded wire. It mirrors the box badge and carries the segment's role/arbitration answer in every role. |

`<name>` comes from the box, so a box moved to another port or VLAN keeps its node names and the
links onto them. It is the name the console's stagebox registry
(`~/.local/state/openmixer/stageboxes.json`) holds for the box, else the box's address:
`reac-capture.drums`, or `reac-capture.reac-00-40-ab-c4-80-41`. Letters are lower-case, and every
run of other characters is one `-`. The registry is read when the box arrives. `--name` and
`REAC_NAME` win over it. A segment that has joined another master names no box: its nodes carry the
interface name, or no suffix on the first segment.

A client keys on the `reac.segment` property, which stays with the segment, rather than on the node
name, so the same segment stays addressable when the box moves away, or when the role swaps and the
other node becomes its door.

## Writing — `SPA_PARAM_Props`

Every write is one `set-param` on `SPA_PARAM_Props`, carried in SPA's extensible
`SPA_PROP_params` bag as alternating (String key, value) pairs. The node enumerates the
vocabulary in its `SPA_PARAM_PropInfo`, so a client discovers it:
`pw-cli enum-params <id> PropInfo`.

| key | value | node | effect |
|---|---|---|---|
| `reac.headamp.<wireCh>.phantom` | `0` \| `1` | playback | 48 V on one box preamp |
| `reac.headamp.<wireCh>.pad` | `0` \| `1` | playback | the box's own −20 dB pad |
| `reac.headamp.<wireCh>.sens` | `0 .. reac.headamp.sens.max` | playback | preamp sensitivity, 1 dB per step under `dBu = -10 - value + (pad ? 20 : 0)` |
| `reac.cfg.rate` | `44100` \| `48000` \| `96000` | playback, capture | the REAC pace this segment runs at; an accepted change re-clocks the segment and the box re-enrols |
| `reac.cfg.role` | `0` (master) \| `1` (slave) | playback, capture | which end of the desk↔stagebox pairing this segment presents |

`<wireCh>` is the absolute REAC wire channel in decimal — `reac.headamp.base + (box input −
1)`. Values arrive as Bool, Int or Float, so a toggle, a spin button and a slider each send
their natural encoding. A write from a bare shell is one command:

```
pw-cli set-param <playback-id> Props '{ params = [ "reac.headamp.34.phantom", 1 ] }'
```

`set-param` exits 0 whatever the node does with the cell. **The answer is a property**, and
that is the reason each write door below has a `.state` / `.refused` pair beside it.

## Reading — the head-amp door

All on `reac-playback[.<name>]`, the node that consumes the control keys, so one lookup
yields the shape, the address, the travel, what is asserted, and why a write was refused.

| property | value | meaning |
|---|---|---|
| `reac.headamp.channels` | decimal | preamp-capable box inputs; `0` until a model is recognised |
| `reac.headamp.caps` | `phantom,pad,sens` | the capability tokens a client builds its rows from |
| `reac.headamp.base` | decimal, or `none` | the box's announced chassis strap — the wire address of its first input |
| `reac.headamp.sens.max` | decimal (`55`) | the top step of the sens travel. A client renders the range it receives; a model with a different travel needs no new client |
| `reac.headamp.asserted` | `ch:param=value,...`, `""` when nothing is set | the cells **this daemon** sends the box that is there, the stored and the configured ones too. A cell just written is absent until a frame that really left carried it, about 0.4 s; when that frame was lost the cell is sent again. `param` is `0` phantom, `1` pad, `2` sens |
| `reac.headamp.state` | `applied` \| `unavailable` | whether this segment has preamps reac-pw can address at all |
| `reac.headamp.refused` | `none` \| `no-box` \| `box-master` \| `no-base` \| `bad-key` \| `out-of-range` | why a write does not reach the wire |
| `omx.caps` | a JSON object, `""` with no box | the box's preamps in the console's node-capabilities format: its key and model, the number of inputs, the capture node they arrive on, and the range of phantom, pad and gain in dB. A box with no outputs has it on its capture node |

`asserted` is a readback of **our** assertions, never a report from the box: the protocol has
no head-amp readback in the other direction, so nothing on the wire ever confirms a cell.
It outlives a box drop, because it is exactly the table reac-pw replays at the box's next
establishment — the one mechanism that restores 48 V after a power-cycle, and after a
restart of the daemon ([ENV-KNOBS.md](ENV-KNOBS.md#what-the-daemon-keeps)). The table belongs
to the box, by its MAC: when another box joins, the property changes to that box's cells,
and before any box has joined it holds the configured ones.

The refusal codes, and which are standing facts:

| code | it means | standing? |
|---|---|---|
| `no-box` | no model is recognised, or no box has joined yet, so there are no preamps to address and no box to keep a value for | yes, until a box enrols |
| `box-master` | the box's REAC Mode switch is on M. Its preamps are configured through its serial port and no head-amp record exists on that wire in either direction | yes, for that segment |
| `no-base` | a box, but no announced chassis strap. There is no wire address, and `0` is not a safe guess — it addresses an S-1608's preamps 32 slots low, silently | yes, until the strap arrives |
| `bad-key` | the key does not address a cell: a non-numeric channel, no `.` after it, an unknown param name | no — only an arriving write produces it |
| `out-of-range` | it addresses a cell the wire does not have, or a value the range does not admit | no — only an arriving write produces it |

A refusal moves nothing: the cell reaches no send table, so there is no setting waiting to be
pushed at a box that arrives later.

## Reading — the segment

| property | node | meaning |
|---|---|---|
| `reac.segment` | playback, capture | the segment's name; what a console keys its row on |
| `reac.link-state` | playback, capture | the box link as one word |
| `reac.box-model`, `reac.box-width`, `reac.box-source` | playback, capture | the recognised model, its `in×out` width, and whether it came off the wire |
| `reac.box.mac`, `reac.box-firmware`, `reac.box.reac_version`, `reac.box-hw` | playback, capture | the box's own address and identity page |
| `reac.rate`, `reac.rate.source`, `reac.rate.drivable` | playback, capture | the pace this segment runs at, whether it was asserted or taken by convention, and the rates it can drive |
| `reac.cfg.rate.state` / `reac.cfg.rate.refused` | playback | the answer to a `reac.cfg.rate` write |
| `reac.role` | playback, capture | the role this segment is RUNNING, never the latest request |
| `reac.cfg.role.state` / `reac.cfg.role.refused` | playback, capture | the answer to a `reac.cfg.role` write |
| `reac.master.state`, `reac.master.mac`, `reac.master.refusal`, `reac.master.conflict`, `reac.master.rival.kind`, `reac.pace.source` | capture | who drives this wire, and why we did or did not take it |
| `reac.discovery.scope`, `.state`, `.seq`, `.devices` | playback | what this NIC has heard |
| `reac.health.*` | playback | the pacer's own telemetry — see [HEALTH-TELEMETRY.md](HEALTH-TELEMETRY.md) |

## Reading — the ROSTER, including the segments that have no node

The two nodes above exist only where there is **something to carry** — a box recognised, a
master to tap, or a width the operator pinned. A wire that is listened to or knocked on has
no node at all, by ruling. So the daemon publishes ONE more node, for itself:

| | |
|---|---|
| `node.name` | `reac-pw` |
| `media.class` | `Reac/Roster` — a class no session manager has a rule for, so nothing links or routes it |
| ports | none |
| find it by | the property `reac.roster = 1`, never the name |

Its properties are the roster, one index-keyed group per segment the daemon runs:

| property | meaning |
|---|---|
| `reac.roster.n` | how many groups there are |
| `reac.roster.<i>.name` | the interface name — the segment's identity, and what a reader keys on. The index is an ORDER (byte order of the names), not an identity |
| `reac.roster.<i>.state` | `listening` \| `knocking` \| `trunk` \| `probing` \| `established` \| `slave` \| `tap` \| `refused` \| `ignored` |
| `reac.roster.<i>.status` | what was found on this wire and what the daemon is doing about it, in one plain sentence for a person to read; never parsed |
| `reac.roster.<i>.model` | the recognised box in `reac.box-model`'s own vocabulary (`s1608`, `s4000s`), or `none` |
| `reac.roster.<i>.role` | `auto` \| `master` \| `slave` \| `tap`, as RESOLVED — never as asked |
| `reac.roster.<i>.source` | `autodetected`, or `conf:<file>` naming the file that pinned it |
| `reac.roster.<i>.width` | the published pair's `in/out`, `0/0` where there is no pair |

The same node lists the PORTS: one group per physical network interface, VLANs folded into it. This is
the read-back of the Listener setting; [the README](../README.md) says what makes a port one.

| property | meaning |
|---|---|
| `reac.port.n` | how many groups there are |
| `reac.port.<i>.name` | the interface name, never a VLAN's. The index is an order, not an identity |
| `reac.port.<i>.setting` | `auto` \| `listener` \| `free`, as the conf asks |
| `reac.port.<i>.state` | `listening` (deciding, nothing sent yet) \| `clear` (no other master heard) \| `listener` \| `vlan-listener` (one VLAN is silent) \| `absent` |
| `reac.port.<i>.reason` | why it is a listener: `set` \| `heard` \| `conflict`, or `none` |
| `reac.port.<i>.master` | the other master's address, or `none` |
| `reac.port.<i>.vlan` | the VLAN it was heard on, `0` untagged, or `none` |
| `reac.port.<i>.kind` | what that master is, or `none` |
| `reac.port.<i>.block` | the kernel block found on the port: `drop` \| `hold` \| `host` (the machine's own network port, not blocked) \| `none` |
| `reac.port.<i>.sent` | frames that left the silent port since reac-pw started, by the port's own counter, or `none` |
| `reac.port.<i>.dropped` | frames the block stopped, or `none` |
| `reac.port.<i>.fault` | `none`, or the first that holds of `host-network` \| `sent` \| `drop-missing` \| `drop-lost` \| `second-master` \| `pinned-master` (another master was heard on a port pinned `master`) \| `crowded` (more VLANs than can be listened to, so nothing is sent) \| `keeper-stopped` (the reac-pw-listener service is not running) \| `not-kept` (the port has an alias of the operator's, so a reboot is not covered) |
| `reac.port.<i>.fault.text` | the fault in one sentence for a person; never parsed |

The first three states are a wire with no engine on it yet:

| state | the wire | what goes out on it |
|---|---|---|
| `listening` | linked, and nothing has decided it: inside the 500 ms masterless observation, or heard but not yet classified | nothing |
| `knocking` | no master on it and no box heard: the knock is out ([KNOCK.md](KNOCK.md)); the status counts the frames sent and the PHY edges made, and says when the wire is the host's | one master cycle's 347 control frames, no audio filler, never the stream; one knock per period, doubling up to 30 s. On a NIC the host uses (an address beyond link scope, a stacked netdev, a default route): no PHY edge |
| `trunk` | a parent whose VLANs carry tagged REAC; its sub-interfaces are the segments, it is not one | nothing |

`probing` is a master engine that has started and has not yet granted a box. Its status
says which of three it is: a box answered the knock and is being enrolled; the role is
pinned `master` in the conf and it streams on link with no box yet; or neither. Only the
first says "answered". An unpinned master with no box stops within 2 s of its last box
frame (at once when libreac gives an enrolled box up) and the wire goes back to `knocking`.

The node is created once and lives for the process: every change is a property update, so a
client that has found it once never has to find it again. It is a READ surface only — a role
is still written on the segment's own door (`reac.cfg.role`), or pinned across restarts in
the conf.

Environment knobs are a separate surface and live in [ENV-KNOBS.md](ENV-KNOBS.md): they
configure a segment at start-up, where these properties and params drive it while it runs.
