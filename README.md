# reac-pw

PipeWire-native Roland REAC endpoint. A `libpipewire-0.3` client that puts the
REAC fabric into the PipeWire graph as nodes instead of a fixed point-to-point
bridge. Once REAC is a graph node, every destination is a `pw-link` away:
monitor on a DAC, emit AES67 through `module-rtp-sink`, or record to a file —
same node, no new code per destination. See [docs/OUTPUTS.md](docs/OUTPUTS.md)
for the routing recipes.

## What it is

The **RX source node**, `reac:capture`, is an `Audio/Source` fed from a live
REAC wire (AF_PACKET, EtherType `0x8819`) or a pcap replay. The **TX sink
node**, `reac:playback`, is a working REAC **master**: it encodes the graph's
PCM into the downstream broadcast, clocks the wire from a `SCHED_FIFO` cadence
pacer, and drives the JOIN/HOLD handshake so a real Roland stagebox slaves to
it. A `--role slave` build does the reverse: it locks to an external master's
cadence and returns its inputs upstream as a stagebox's mic channels.

reac-pw itself is only the PipeWire binding — the RX/TX nodes, head-amp/rate/
role properties, and `main()`. The REAC byte layout, the cdea/cfea control
plane, the master and slave establishment FSMs, and the transport underneath
them (sockets, the lock-free ring, the cadence pacer, interface/VLAN scanning)
all live in [libreac](https://github.com/FreeREAC/libreac) and
libreac-transport, both at `>= 1.14.1`; reac-pw links against them rather than
reimplementing any of it.

Target: Fedora + PipeWire 1.4.

## Install

reac-pw is published, signed, in the FreeMixer package channel, for Fedora 44 (x86_64, aarch64) and for
Debian bookworm and trixie, including Raspberry Pi OS (amd64, arm64). `libreac` and `libreac-transport`
come from the same channel and are installed with it.

Fedora:

```
sudo dnf install https://www.openmixer.org/rpm/openmixer-release.noarch.rpm
sudo dnf install reac-pw
```

Debian and Raspberry Pi OS:

```
curl -fsSLO https://www.openmixer.org/deb/openmixer-release.deb && sudo apt install ./openmixer-release.deb
sudo apt update
sudo apt install reac-pw
```

`reac-pw` needs `libreac >= 1.14.1` (the REAC control plane) and `libreac-transport >= 1.14.1` (the
sockets, pacer, real-time threads and VLAN transport). The package sets the file capabilities
the daemon needs (`cap_net_raw,cap_net_admin,cap_sys_nice`), so it runs without root.

**Enabling the service — automatic for one logged-in user, otherwise a manual, per-user step.** The package installs
`reac-pw.service` as a systemd **user** unit (`/usr/lib/systemd/user/reac-pw.service`
— a bare system unit has no `HOME` and cannot find `~/.config/reac-pw/` or the
operator's PipeWire socket). No package scriptlet enables it GLOBALLY, on
install, upgrade or otherwise (since 1.0.19 — `%post` used to call
`systemctl --no-reload preset --global reac-pw.service`, and `--global` is not
scoped to the user running `dnf`: it applied to every systemd **user** instance
on the host, present or future, including one `sudo` spawns for root. Measured
2026-09-18: `sudo dnf install reac-pw-1.0.18` started a second daemon under
root's user manager, which won the abstract segment-lock socket and locked the
console user's own daemon out — "the segment is held" and every box vanished
until the root instance was killed by hand).

The package does the one safe thing instead: after the transaction, if there is **exactly one** real interactive login session on the host (logind class
`user`, never root), it enables and starts the unit for that user through their own
manager. Nobody logged in, several users, root only, or a lingering user with no
login: it touches nothing. In those cases run this once, as the console user:

```
systemctl --user enable --now reac-pw
```

**A hand-installed copy shadows the packaged unit.** If `~/.config/systemd/user/
reac-pw.service` exists (from before the RPM shipped one, or from following an
older version of this doc), it takes priority over `/usr/lib/systemd/user/
reac-pw.service` and every future `dnf upgrade` will appear to change nothing —
remove it before enabling the packaged unit:

```
systemctl --user list-unit-files reac-pw.service       # should say /usr/lib/systemd/user
rm -f ~/.config/systemd/user/reac-pw.service
systemctl --user daemon-reload
systemctl --user enable --now reac-pw
```

A package never writes into `$HOME` to fix this for you — removing a hand-written
file has to be a deliberate, visible step, not a postinst side effect.

**NetworkManager stays off the REAC interfaces.** A REAC wire carries raw
Ethernet frames and needs no address. When NetworkManager manages it, every time
reac-pw takes the link down and up to wake a box that has dropped, NetworkManager
removes and re-adds the link-local addresses it put there, and a web browser
treats each of those changes as a network change and drops all its connections,
the console's included.

So the package ships a small system service, `reac-pw-nm-unmanaged`, enabled on
install. reac-pw marks each interface it serves with the alias `reac-pw:served`
(and each VLAN it creates carries `reac-pw:minted`); the service writes those
interfaces into `/etc/NetworkManager/conf.d/90-reac-pw.conf` as
`unmanaged-devices`, asks NetworkManager to re-read it, and keeps those links up
with IPv6 off, which NetworkManager did for them before. Nothing names an
interface by hand. An interface stays listed across reboots; to give one back to
NetworkManager, run `/usr/lib/reac-pw/reac-pw-nm-unmanaged --forget IFNAME` as
root (reac-pw marks it again if it serves it again). An interface whose alias the
host already set, and a VLAN sub-interface the host made, are never marked.
Removing the package removes the file.

**From source.** See [BUILDING.md](BUILDING.md).

## Run

```
reac-pw --pcap capture.pcap --rate 48000             # offline replay
reac-pw                                              # the packaged shape: hears its segments
reac-pw --live reac0 --tx reac0                      # master, pinned to one NIC
reac-pw --live reac0 --role slave --tx reac0         # slave: we slave to a desk
```

**The packaged shape configures nothing.** With no flags, reac-pw sniffs every
linked Ethernet interface passively; the first REAC frame it hears turns that
interface into a segment. A desk mastering the segment is joined as a slave, a
segment with a box and no master is taken as master after a three-second hunt
and the box is granted, and a stagebox strapped to master mode is refused with
the remedy named. Nothing has to be configured for a normal box to appear.

**The master learns the box from the wire.** reac-pw starts knowing nothing,
probes, and waits — no box present is a normal state. When a box declares
itself, the master allocates its head-amp slots and sizes `reac:capture` /
`reac:playback` to its real input/output width. Swap the box and that
re-derives; unplug it and it is forgotten.

## Configure

The main flags: `--live IFNAME` (live capture, repeatable for several
segments), `--pcap FILE` (offline replay), `--role master|slave`, `--rate
44100|48000|96000` (a master defines the rate; a slave auto-detects it),
`--tx IFNAME` (the REAC TX NIC), `--box-channels N` / `--box-model
s1608|s0808|s4000s` (a slave's own declared width/identity), `--name NAME`
(node-name suffix, for more than one master on one graph), `--src-mac`, and
`--headamp CH:PARAM:VALUE` (a master's re-asserted head-amp table). Run
`reac-pw --help` for the full, current list.

With no flags at all — the packaged shape — reac-pw works the rig out for itself:
every linked Ethernet interface is sniffed, the first REAC frame heard makes it a
segment, every VLAN sub-interface is an interface like any other, a tagged VLAN id
with no sub-interface is created or named in a refusal, and every segment's ROLE is
`auto`: a master on the wire makes the port a Listener, which sends nothing (next), and a
silent wire is listened to and KNOCKED on, never flooded (below). Nothing in the
environment can change a role.

### A port with somebody else's master on it sends nothing

After every link-up a port listens for 3 s, untagged and on every VLAN, before reac-pw
sends anything on it. A REAC master heard there, a desk or a box switched to master, makes
the port a **Listener**: what is on the wire is served as a tap, and the kernel drops every
frame any program tries to send on that port or on a VLAN of it. It stays a Listener when
the master leaves, and across a replug, a restart and a reboot, until you release it.

```
[port enp131s0]
listener = no      # released: listen first, then the roles decide; joining a master TRANSMITS
#listener = yes    # a Listener always, whatever a role says
```

A segment you pinned `slave` or `box` has been told to join, so a master heard there does
not silence its port. If a second master appears where reac-pw is already the master, it
stops and the port becomes a Listener. On a trunk with a segment pinned `master`, or with a
box of ours on another VLAN, only the VLAN that master is on goes silent.

The `reac-pw` node carries `reac.port.<i>.*` for every port: its setting and state, whose
master it is, whether the drop is in the kernel (`block`), how many frames left the port
while it was silent (`sent`, from the kernel's counter, since reac-pw started; 0 is right) and how many
were dropped. `fault` is `none` or one word
([the list](docs/NODE-PROPERTIES.md)), and `fault.text` says it in a sentence.

- **The machine's own network port** is not cut off: reac-pw is silent there, other programs
  are not, and `fault` says so. Only `listener = yes` puts the drop on it. It stays that
  when its address goes, and a port NetworkManager manages counts as one before it has an
  address, so a REAC port should be left unmanaged or set `listener = yes`.
- **`reac-pw-listener`**, a small system service with a udev rule, puts the drop back at boot
  and on a replug, before the link comes up. It reads which ports from the alias reac-pw
  writes on them and keeps them in `/etc/reac-pw/listeners`. A port that already has an alias
  of yours is not covered: `fault` says `not-kept`.
- **Not covered:** a program that sends with `PACKET_QDISC_BYPASS` goes round the drop. `sent`
  counts its frames and `fault` reports them.
- `--live` runs are told their role on the command line and do not listen first; only
  `listener = yes` refuses them.

### A silent wire: listen, then knock

A master never pours its stream onto a wire, for as long as the daemon runs, to find out
whether a box is there. Once the port has listened (above), a wire that carries no REAC frame for 500 ms has no master on it,
and a cold stagebox on it says nothing until a master speaks. So the daemon KNOCKS
([docs/KNOCK.md](docs/KNOCK.md) has the numbers and every citation):

- a **knock** is one hunting cycle of libreac's own master with every audio filler slot
  left empty: the scene transfer (header, 341 chunks, final), the channel map and the
  announces, 347 frames per 2.7 s cycle, 341 of them inside a 0.68 s burst. That is the
  knock's one content; nothing the daemon does sends the stream onto a wire no box has
  answered on, and no conf line can make it;
- the period doubles with every knock nothing answers (2.7, 5.4, 10.8, 21.6 s) up to
  30 s, so a wire with nothing on it carries one control cycle every 30 s. A frame heard
  after a silence, or a link that comes up, starts the period again.

**What is proven.** Both box families on the rig, an S-1608 and an S-4000S-3212, answer
the knock within a second of it, on a direct cable and on a VLAN of a trunk (75 answers
over 2026-10-27's takes). libreac's `fake_box` answers it too. A box family that does not
is recorded as such in [docs/KNOCK.md](docs/KNOCK.md), never streamed at to find out.

The first frame heard from a box ends the knock. The master stream starts only then, and
the box's answer is handed to it, so the box that committed the knocked scene is enrolled
by the master that follows. A master whose box goes away stops streaming on the poll that
shows it: at once when libreac's master gives an enrolled box up (its own ~6.5 s
ride-through, as a desk does), or 2 s after the last box frame while it is still courting;
then the wire is listened to and knocked on again.

A box straight on a NIC is found this way with nothing written in a file. A trunk parent
knocks untagged like any NIC until tagged REAC is heard on one of its VLANs; from then on
it is not a segment, it stops knocking, and its VLAN sub-interfaces are the segments.

A NIC the host itself uses is never bounced and never streamed at. The daemon reads from
the kernel whether an interface carries an address of a scope wider than link, a netdev
stacked on it (a VLAN sub-interface) or a default route; on such an interface a stream
knock is sent as a control knock, and the wake ladder that takes a bare NIC down for a
moment to wake a box that dropped refuses the edge and says why. A box behind that NIC
is reached through its VLAN, which is a wire of its own and is knocked on in full.

### Supported configurations

Two, ruled on the rig on 2026-10-27, and both proven there the same day:

- **An untagged NIC carries one REAC box.** A direct cable, or an access port of a switch: the
  NIC is a bare wire, it is knocked untagged, and the one box on it answers. Other nodes with
  IP addresses may share the wire (a camera, a router, a control surface on its own raw
  protocol); a box ignores everything that is not REAC and so does the daemon. What may not
  share it is a flood: a box's port is 100 Mbit/s and its stream fills it, so anything the
  switch floods to every port (broadcast, unknown multicast) reaches the box's port too.
- **A tagged NIC (a trunk) carries as many VLANs as needed, one box per VLAN, every box
  tagged.** Each box sits on an access port of a VLAN the trunk carries; the daemon serves
  each VLAN on its own sub-interface. A box on the trunk's native (untagged) VLAN is NOT
  served: the daemon says `untagged REAC on a trunk's native VLAN is not served; give it a
  tag`. Serving it would need the parent's receive path to tell untagged frames from VLAN
  frames, which the kernel hides from an ordinary socket (reac-pw#60, closed by the ruling).

Mixed layouts are refused by name, never guessed at. A VLAN whose only box is cold sends no
tag for the daemon to find it by, so a trunk's VLANs are declared once and minted cold
(next section).

### A box behind a trunk

A VLAN's sub-interface is created when its tag is heard on the parent (a tagged frame of
any kind names the VLAN). A box that already speaks names its VLAN by itself, and so does a
cold box that powers up, or whose switch port comes up, while the daemon runs: its
presence flood is tagged on the trunk. A cold box that came up BEFORE the daemon and has
been silent since sends nothing a trunk can carry, so nothing names its VLAN, and naming
it as `[segment <nic>.<vid>]` in the conf does not create it either (that rule is the
2026-09-23 ruling in `src/reac_declared_vlan.h`).

For that box the trunk's VLANs are **declared once** (reac-pw#99, the owner's ruling of
2026-11-15 for the fibre bench, where every box is cold behind the switch):

```
[trunk enp131s0]
vlans = 11 12 13 14
```

Each `enp131s0.<vid>` is then minted at start, and again whenever the parent appears or
the sub-interface goes, marked `reac-pw:minted`, and knocked on like any wire — bounded,
backed off, never streamed at — so a box that has been silent since before the daemon
started hears the knock on its own VLAN and answers it. Silence does not release a declared
VLAN, and the exit removes exactly the ones the daemon minted; a sub-interface the host made
is adopted and left as found. The list is a setting the console carries with the show and
writes through its drop-in (`reac-pw.conf.d/50-openmixer.conf`) in these same words; by
hand it goes in `reac-pw.conf`. An id that is not 1..4094, one listed twice, or more than
the daemon serves on one trunk refuses the line by name and keeps what an earlier file said.
Without a declaration the sub-interface can still be made in the host's network config
(`ip link add link <nic> name <nic>.<vid> type vlan id <vid>`, or a systemd-networkd
`.netdev` as in [docs/fedora-network.md](docs/fedora-network.md)), and the daemon knocks on
it like any NIC.

To override ONE segment — a switch mirror port, a recorder, a NIC to leave alone —
write `~/.config/reac-pw/reac-pw.conf` by hand (`[segment IFNAME]` with `role =` or
`ignore = yes`); nothing generates that file. See
[packaging/reac-pw.conf.example](packaging/reac-pw.conf.example).

Everything above the built-in default EXCEPT the role can also be set through a
layered environment/config lookup — the command line wins, then the process
environment, then a per-segment key, then `~/.config/reac-pw/reac-pw.env`,
then `~/.config/openmixer/reac.env` as the last resort. See
[docs/RATE-AND-CLOCK-CONFIG.md](docs/RATE-AND-CLOCK-CONFIG.md) for the full
precedence and [docs/ENV-KNOBS.md](docs/ENV-KNOBS.md) for every `REAC_*` /
`REACPW_*` variable, what it does, and its default.

On Fedora, setting up the REAC interface itself (VLAN, address-less link) is
covered in [docs/fedora-network.md](docs/fedora-network.md).

## Roles, and the recorder rule

`--role master` (the default) makes reac-pw drive the cdea/cfea handshake and
own the clock — a real stagebox slaves to it. `--role slave` makes reac-pw a
box slaved to an external master: the master drives the handshake and owns the
clock, and reac-pw locks to its cadence and returns its own inputs upstream —
this is the shape a recorder uses to capture a live desk's buses.

**The recorder rule.** A REAC segment holds one box session per slot. If
reac-pw is already a granted slave on a venue's segment when one of the
venue's own boxes power-cycles, the desk has no way to notice the real box is
back — it keeps feeding the session it already has, and the real box never
re-enrols. Run reac-pw's slave role only after the venue's own boxes are
already enrolled, and take it off the segment before a box that needs to
reboot mid-show is expected to come back.

## Node model

The REAC broadcast is always 40 ch × 12 samples × 3 B; the sample rate lives
in the packet rate, never on the wire.

- **`reac:capture` (source).** Mono-F32 output ports, sized to the recognized
  box's real input width. A non-realtime feeder thread reads, validates and
  decodes frames into a lock-free ring; the only realtime code dequeues one
  quantum per channel. The node is always a **follower**: the sound card drives
  the graph and PipeWire resamples REAC into it.
- **`reac:playback` (sink, the REAC master).** Mono-F32 input ports; a
  realtime `process()` encodes each 12-sample group and hands it to a
  lock-free TX ring. A dedicated `SCHED_FIFO` pacer thread emits one frame per
  slot at a fixed rate and drives the JOIN/HOLD handshake onto the broadcast.
  On underrun it emits silent filler to keep the link alive. The frame's egress
  instant is a `SO_TXTIME` launch time the kernel's ETF qdisc releases — the
  default since 2026-09-14, ~10x tighter than the thread's own wake, with the
  daemon installing and removing that qdisc itself (`REACPW_PACER=thread` opts
  out; libreac's `docs/ETF-PACING.md` has the measurements). It also exposes
  standard `SPA_PARAM_Props` volume/mute/channelVolumes, so `wpctl
  set-volume`, the desktop mixer and WirePlumber attenuate the box outputs
  like any other PipeWire sink. There is one volume and it is applied once: a
  bare `volume` sets every output, `channelVolumes` sets each. The outputs start
  at unity, and the session manager does not store or restore their volume. It
  also states its own transmit health as node
  properties — see [docs/HEALTH-TELEMETRY.md](docs/HEALTH-TELEMETRY.md).

Both nodes are also the whole control surface: a client reads node properties
and writes node params, with PipeWire session access as the only gate. The
segment's rate and role, the box badge, and the stagebox head-amp door — its
per-channel phantom/pad/sens params, the travel, what reac-pw is asserting and
why a write was refused — are one table in
[docs/NODE-PROPERTIES.md](docs/NODE-PROPERTIES.md). A GUI over exactly that
door: [reac-stageboxes](https://github.com/FreeREAC/reac-stageboxes), a
desktop app for the preamps.

## Tools

`tools/` carries the on-wire diagnostics used to measure a running daemon; see
[BUILDING.md](BUILDING.md).

## Known issues

A box that boots while reac-pw is a slave on its segment does not enrol with
the desk: reac-pw's slave keeps streaming while ungranted, and the desk keeps
one box session per segment, so it never notices the real box rebooted and
never reopens the slot. With reac-pw off the segment, the desk drops the
session in a few seconds and the box enrols. This is the failure the recorder
rule above exists to avoid.

## Licence

GPL-3.0-or-later. See [LICENSE](LICENSE) and [NOTICE](NOTICE).

REAC is not a published protocol; everything here was measured. The entry
points for the protocol itself are
[libreac's `docs/REAC-CONTROL-PLANE.md`](https://github.com/FreeREAC/libreac/blob/main/docs/REAC-CONTROL-PLANE.md)
and `reac-protocol`'s `spec/reac.ksy` / `wire-format.md`.
