# Environment knobs

Every `REACPW_*` / `REAC_*` environment variable reac-pw reads, one line each — the
same list `reac-pw --help` prints. The contract for all of them: **unset = default
behavior, byte-identical on the wire.**

These configure a segment at start-up. What drives it while it runs is the node
properties and params in [NODE-PROPERTIES.md](NODE-PROPERTIES.md) — the rate, the role
and the stagebox head-amp door.

Per-segment keys (`REAC_RATE_<segment>`, `REAC_SRC_MAC_<segment>`, ...) live in
`~/.config/reac-pw/reac-pw.env` and take precedence over the bare key, which is only
a floor. `--rate`, `--src-mac` and the other command-line flags still win over both
when given, and **every knob in the table below is also settable generically** with
`--set KEY=VALUE` (repeatable), at the same highest precedence, whether or not it has
its own named flag — `reac-pw --help` lists every key this accepts.

PRECEDENCE, HIGHEST FIRST: **cli** (`--set KEY=VALUE` or a named flag) > **env** (the
process environment) > **conf** (`~/.config/reac-pw/reac-pw.env`, then
`~/.config/openmixer/reac.env`) > the built-in default.

A numeric knob (`REACPW_GRANT_DWELL_MS`, `REACPW_GRANT_DWELL_S`, `REACPW_CATCHUP_MAX_SLOTS`,
`REACPW_BOX_MASTER_PRESILENCE_MS`, `REACPW_GUARD_FLOOR_FRAMES`, `REACPW_LINK_MBIT`) must be a whole decimal number in its
range with nothing after it. Anything else is refused at start, by name, with exit 2 --
`5s` is not 5 and `-1` is not accepted where only a count is.

## The ROLE is not here, and neither is a VLAN declaration

**No `REAC_ROLE` key exists** (2026-09-16). A segment's role is
autodetected from the wire, and the one thing that overrides it is a hand-written
`~/.config/reac-pw/reac-pw.conf` — see the segments design
(`2026-09-16-segments-and-roles-are-autodetected`) and `packaging/reac-pw.conf.example`.

```ini
[segment enp131s0.11]
role = tap        # auto | master | slave | tap   (default: auto)

[segment enp131s0.13]
ignore = yes      # never sniffed, served or minted
```

## A VLAN segment is DECLARED by being named — in reac-pw.conf

A `[segment <parent>.<vid>]` section **declares that VLAN segment**. Naming it is the whole
act; a section with no keys at all is a declaration. (The old forms — a per-segment KEY whose
name split as `<parent>.<vid>`, and a `~/.config/reac-pw/<parent>.<vid>.env` file — are gone
with the role key: both declared a segment as a side effect of a role projection, so the
declaration outlived what declared it.)

Every declared segment's `<parent>.<vid>` netdev is created and brought up **at start**,
and again whenever its parent appears — the daemon may start before NetworkManager has
brought the trunk up. It carries the `reac-pw:minted` interface alias, so a clean exit
removes exactly what it created and a netdev the host made is adopted and left untouched.

This is not the same path as the trunk detector, and it exists because that path cannot
cover a cold boot: `reac_topo` mints a VLAN when it HEARS a tagged REAC frame, every box
on a trunk is a slave, a slave says nothing until a master speaks, and the master cannot
speak until its segment's netdev exists. A VLAN that is heard and not declared keeps that
behaviour unchanged.

| Knob | Effect | Default |
|---|---|---|
| `REAC_TX=IFNAME` | The REAC TX NIC for this segment (master: the downstream sink; slave: the upstream return + handshake socket). | the same interface as the live/RX NIC |
| `REAC_MIXER=m200\|m300\|m5000` | Master role: which desk name reac-pw logs as. Does not set the wire's pace-code byte — that comes from `--rate` alone, and grants are box-defined, so any box locks regardless of profile. | `m200` |
| `REAC_NAME=NAME` | PipeWire node suffix (`reac-capture.NAME`, `reac-playback.NAME`) so more than one segment can coexist in the graph. | the box's name or address ([Node properties](NODE-PROPERTIES.md)); the interface name while no box names the nodes |
| `REAC_HEADAMP="CH:PARAM:VALUE ..."` | Master role: the per-channel head-amp table the master sends to every box (space or comma separated). A cell a client set on a box since wins over it there ([What the daemon keeps](#what-the-daemon-keeps)). `CH` is the head-amp channel, `PARAM` is `phantom`\|`pad`\|`sens`, `VALUE` is 0/1 for phantom/pad or a raw SENS code. | unset (nothing configured) |
| `REAC_BOX_CHANNELS=N` | Slave role: our own declared input width (even, 2..40; 8 = S-0808, 16 = S-1608, 32 = S-4000S). Sets the cold-connect/upstream/heartbeat width. **IGNORED under `role = box`** (2026-09-17 spec §2a, §5): a box row's `in_ch`/`out_ch` are its only width, and the key is read there only to be NAMED as ignored at start. | 16 |
| `REAC_SRC_MAC=aa:bb:cc:dd:ee:ff` / `REAC_SRC_MAC_<segment>` | Our on-wire source MAC. | the TX NIC's own hardware address |
| `REAC_RATE=44100\|48000\|96000` | The REAC sample rate for a segment. A master defines the rate; a slave auto-detects it from the wire cadence. | 96000 (master); auto-detected (slave) |
| `REACPW_GRANT_ON_DECLARE=0` | Master role: opt out of ending the grant dwell as soon as the box declares itself, restoring the full wall-clock hold. The dwell is a cap for a box that has not declared, not a wait. | on (end on declare) |
| `REACPW_GRANT_DWELL_S=N` | Master role: the grant-dwell cap, in whole seconds, 0..3600 (0 = unset). | built-in ~1.6 s (a real M-200 holds a cold box ~27 s) |
| `REACPW_GRANT_DWELL_MS=N` | Master role: the grant-dwell cap, in milliseconds — finer-grained than `REACPW_GRANT_DWELL_S`, 0..599999 (0 = unset). Whichever is set wins; unset both and the built-in applies. | built-in ~1.6 s |
| `REACPW_EST_SCENE=1` | Master role, rig falsification switch: stream a scene push into every FILLER slot the locked cadence leaves after the 1/s cfea and chanmap heartbeats keep theirs, to test whether that (not the cadence lock) is what a slow box needs. | unset (no added scene pushes) |
| `REACPW_BOX_MASTER_FRAME=box` | Box-master role, rig experiment: imitate the S-1608's own frame exactly (340 B at the master's width, unicast) instead of the ruling's 40-ch mixer frame. Any other value (or unset) is the mixer frame. | unset (40-ch mixer frame) |
| `REACPW_BOX_MASTER_BURST=chanmap` | Box-master role, rig experiment: burst the chanmap section instead of the default cadence. | unset (default cadence) |
| `REACPW_BOX_MASTER_FILL=noise` | Box-master role, rig experiment: fill unused slots with noise instead of silence. | unset (silence) |
| `REACPW_BOX_MASTER_PRESILENCE_MS=N` | Box-master role, rig experiment: milliseconds of silence to send before the first real frame, 0..600000. | 0 |
| `REACPW_GUARD_FLOOR_FRAMES=N` | libreac-transport's pacer: the ring-depth guard floor, in frames, for the M5 depth sweep — lets a sweep step change the floor without a rebuild. A whole number of frames, 96..4096 (libreac's `REAC_PACER_GUARD_FLOOR_MIN`/`_MAX`); anything else is refused at start, by name (exit 2). | the compiled `REAC_PACER_GUARD_FLOOR_FRAMES` |
| `REACPW_NO_HEADAMP=1` | libreac-transport's pacer: suppress our own head-amp push on establishment, so a box's own state-4 commit promotion stays visible instead of being overwritten ~1.7 s later. A diagnostic affordance, never a service mode. | unset (head-amp armed normally) |
| `REAC_DEBUG=1` | Opt-in RX/source telemetry on stderr, roughly every 2 s: frame/dup/gap counters, ring fill, active channels. | unset (silent) |
| `REAC_IFACES_ALLOW_WIRELESS=ifname[,ifname...]\|*` | Autodetect: opt a wireless interface into the scan. Wi-Fi's jitter makes REAC unworkable without a repacer this project does not have, so use this only for a deliberate, informed exception. | unset (every wireless NIC excluded) |
| `REAC_IFACES_ALLOW_VIRTUAL=ifname[,ifname...]\|*` | Autodetect: opt a virtual interface (bridge, veth, tun/tap, macvlan, bond, a container's interface) into the scan. A REAC segment is a physical NIC or a VLAN on one, read from sysfs; each excluded interface is named once in the journal with the kernel's reason. The namespace test suites, whose segments are veths, set `*`; a rig should not. | unset (every virtual interface excluded) |
| `REACPW_NO_ENROLL=1` | Master role: suppress the pre-grant ENROLL for a box whose width is already known. A rig-test switch, not a new default. | unset (ENROLL sent) |
| `REACPW_CLOCK_FOLLOW=0` | Master role: opt out of disciplining the TX cadence to the best available clock reference (NIC/external PHC > a hardware-driven PipeWire graph clock > the box's counter slope) and free-run on `CLOCK_MONOTONIC` instead. Following steers the period continuously, never phase-steps, prints the reference in use on every change, and free-runs (and says so) when no reference is available. | on (follow the best reference) |
| `REACPW_CLOCK_REF=<substring>` | Designate which device is the clock reference — a case-insensitive substring of its name (e.g. `Babyface`). A designated device outranks the name heuristic; it does not rescue a structurally unusable reference (an HDMI/DisplayPort sink, a software timer), and it does not outrank measured instability. Only consulted while following. | unset (nothing designated) |
| `REACPW_PACER=etf\|thread` | Master role: which backend owns the instant a frame leaves. **`etf` is the default** (operator ruling, 2026-09-14): a `SCM_TXTIME` launch time on every frame off an exact `CLOCK_TAI` grid, released by the kernel's ETF qdisc, so the thread only has to be EARLY rather than punctual — measured on the TX device at ~10x tighter interval spread (sd 28.5 → 2.7 µs) with no rise in the daemon's own CPU. `thread` is the opt-out: `clock_nanosleep` + `sendto`, the egress instant being this thread's wake. **The daemon installs and removes the qdisc itself**, on the device it binds, over rtnetlink — no `tc` line on a rig, and a thread-backend start REMOVES a leftover `etf` root that would otherwise drop every frame it sends. An ETF precondition this machine cannot meet (no `sch_etf`, no `CAP_NET_ADMIN`, a zero kernel TAI offset) makes the DEFAULT log one loud line naming the errno and its fix, run the thread backend, and publish the refusal in `reac.pace.backend-refusal`; an EXPLICIT `REACPW_PACER=etf` still refuses to open instead, because a run that believes it is measuring launch-time pacing while the thread paces is worse than no run. Per-segment (`REACPW_PACER_<iface>`), so one segment can run each arm for a comparison. See libreac's `docs/ETF-PACING.md`. | `etf` |
| `REACPW_PACER_LEAD_US=<n>` | Master role, `etf` only: how far ahead of a frame's launch time the thread hands it to the kernel, in microseconds, 50..50000. The default is two halves: the qdisc's `delta`, 1250 µs, is how late the kernel's release timer may run before a frame is dropped, and the other 1250 µs is how late the thread may wake before a frame leaves off the beat. A lead is buffered audio, so longer is only more latency; shorter leaves the thread less time, and a lead at or inside the `delta` leaves it none. It is also the BUDGET the health line's `wake-late` figure is spent against, and the ETF catch-up budget below comes from it. | 2500 |
| `REACPW_CATCHUP_MAX_SLOTS=<n>` | Master role: how many overslept pacer slots are repaid by staying on the grid instead of re-basing the phase and losing them. `-1` disables repayment; the range is -1..100000 (0 = the default below). **The default is backend-dependent, because the two backends measure lateness against different references.** On `thread` it is 1000 µs of measured worst wake tail — 4 slots at 4000 fps, 8 at 8000. On `etf` it is the LEAD in slots, less one, because the qdisc sends every frame whose launch time is still ahead: on the grid when it is more than `delta` ahead, at once when it is nearer. With the shipped 2500 µs lead that is 19 slots at 8000 fps, 9 at 4000. libreac's pacer works it out and logs it when it opens (`slot-debt catch-up ON`). Setting this keeps what you set, on either backend. | `thread`: 1000 µs; `etf`: the lead less one slot |
| `REACPW_RATE_MATCH=0` | Opt out of holding the rings at the clock boundary. By default each node closes a level loop on its own ring — the sink's TX ring (graph in, wire out) and the capture node's RX ring (wire in, graph out) — and hands the result to its PipeWire resampler through `pw_stream_set_rate`. A ring's fill is the integral of the wire's rate against the GRAPH clock, so what the loop learns is that difference and nothing else, whichever clock owns the graph. The loop is critically damped at 0.003 Hz, clamped at ±1000 ppm (a clamp is counted on the health line), and the correction actually applied is `reac.health.rate-match-ppm` on each node. **In the master role the TX ring is held by the pace instead** (`REACPW_PACER_TRIM`, below), and the capture node's RX ring holds with it; the resampler then stays at its fixed ratio on both nodes and reports `n/a`. Off, neither the resampler nor the pace trim holds a ring. The sink's loop runs only where the graph and the wire share a rate: across a rate change (a 192 kHz graph into a 96 kHz wire) PipeWire 1.6.11's input-direction converter drops blocks of input under a moving ratio, so the sink keeps the fixed ratio there and reports `n/a`. Off, a ring is left to its trim (RX) or depth guard (TX): measured 2026-12-04 with the pacer following a real card, the box return lost 2.5 ppm and would have run dry in about 95 minutes (reac-pw#157). | on |
| `REACPW_PACER_TRIM=0` | Master role: hold the TX ring with the resampler (`REACPW_RATE_MATCH`) instead of with the wire's own pace. **By default the TX ring's level loop trims the pacer's period**: the sink publishes the graph clock reference as the graph driver's own speed against `CLOCK_MONOTONIC` (PipeWire's `rate_diff`, averaged over 1 s and then over 8 s with its step bounded at 0.5 ppm/s, so the reset of PipeWire's DLL after a card xrun moves the pace by a ppm or two; the bounded cycles are counted as `held`) plus the loop's trim (critically damped at 0.003 Hz, clamped at ±120 ppm, a clamp counted). The wire then runs at the graph's rate as the ring measures it, the graph's samples reach the wire untouched (bit-exact), and the box, slaved to that pace, returns its inputs at the same rate, so the capture node's RX ring holds with no resampler either. Each ring is brought to its level once, with silence, where audio starts or has just broken: the TX ring with silent frames ahead of the audio when it starts into an empty ring or ran dry under it, the RX ring by giving the graph silence instead of a read until it holds three reads' worth when the pace takes it over or a read came up short. This works across a rate change too (a 192 kHz graph into a 96 kHz wire), where the sink's resampler cannot be steered. A graph the host clock times (the Dummy-Driver) has no feedforward and is held by the trim alone. The trim is `reac.health.pace-trim-ppm`; the health line prints it with the feedforward, the held samples and the clamps. It needs clock following (`REACPW_CLOCK_FOLLOW`) and steps aside for an operator designation of another device (`REACPW_CLOCK_REF`): there the box or PHC keeps the pace and the resampler holds the ring. | on |
| `REACPW_RT_PRIO=<1..99>` | `SCHED_FIFO` priority for the wire-clock threads (the master pacer, the slave upstream engine) — neither is part of the PipeWire graph. The built-in sits below the whole audio graph on purpose, so a late wire slot never preempts the cycle that fills its own ring. Raise it only on a host whose PipeWire graph runs elsewhere. A value outside 1..99 is refused. | built-in 45 |
| `REACPW_LINK_MBIT=<n>` / `REACPW_LINK_MBIT_<port>=<n>` | What the PHYSICAL port carries, in Mbit/s, for the link-budget admission that refuses a second REAC master on one wire. OVERRIDES `/sys/class/net/<port>/speed`, which reports a veth as 10 Gbit, does not exist in a network namespace, and on a real NIC reports the NEGOTIATION and not a slower uplink behind it. `<port>` is the physical port's name, never a VLAN's — a VLAN's budget is its parent's. The range is 1..1000000. Host-wide, `REACPW_LINK_MBIT` that is `0`, out of range or not a whole number is REFUSED at start (exit 2, named). Per port, `REACPW_LINK_MBIT_<port>` out of range is IGNORED with a line naming it, and the speed is treated as unknown; unknown never refuses. | the port's own `speed`, or unknown |
| `REACPW_LAUNCH_STAMPS=<N>` | Master role, `etf` only (the hardware launch, reac-pw#98): every Nth frame asks the NIC for its TX hardware stamp, and the health line appends `launch-stamps [<if>] n=… error mean/sd/p50/p99/p99.9/min/max ns`, the NIC's stamp minus the frame's launch time. N is a frame count in 1..1000000; anything else is refused by name and the stamps stay off. A refusal to arm (not on etf, running, already armed, no memory, or the NIC cannot stamp on transmit) is named in the journal. Per segment through the conf layers. | unset (off) |

## What the daemon keeps

The preamp values a client sets, 48 V, pad and gain, are kept over a restart of the daemon,
each for the box it was set on.

- **For the box, by its MAC.** A box that comes back is sent its own values in the first
  scene of its establishment, after a restart of the daemon, a power-cycle or a replug.
  Another box in its place, of the same model or not, is sent none of them: it gets the
  configured table (`REAC_HEADAMP`, `--headamp`) and the defaults, 48 V off, until a client
  writes. The log says so once. The last eight boxes a value was set on are kept.
- **For the segment.** There is one file for each interface name, so a box moved to another
  interface starts there with the configured table and the defaults.
- **Where.** `headamp-<interface>` in `$STATE_DIRECTORY` (the packaged unit's
  `StateDirectory=reac-pw`), else in `$XDG_STATE_HOME/reac-pw`, else in
  `~/.local/state/reac-pw`. With no directory that can be written the daemon works, says so
  once, and forgets the values when it stops.
- **When.** At most once a second after a change, and at a normal stop. A daemon that is
  killed loses the last second.
- **Stored or configured.** What was set last wins. A stored value stands over the
  configured one, unless that cell is new in the configuration or was changed there since
  the file was written.
- **A file it does not trust is refused whole**: a wrong checksum, another version, a value
  out of range or any line the daemon would not write itself. The log names the file and
  the reason, and the segment starts as with no file.

To forget a segment's values, stop the daemon and delete its file. `REACPW_NO_HEADAMP=1`
sends nothing, and neither reads nor writes the file; nor does a segment whose box is the
master, or one the daemon only listens to.

## `REACPW_CLOCK_REF` — reference quality tiers

reac-pw grades the clock reference it finds on a five-step ladder — `unusable` <
`marginal` < `ungraded` < `good` < `operator-designated` — and prints the tier next
to the device name on every clock line.

1. **Structurally disqualified is sticky.** Software timers (`clock.system.*`,
   Dummy-Driver, Freewheel-Driver) and display-derived sinks (HDMI, DisplayPort)
   are `unusable`. Nothing lifts that.
2. **The name heuristic can only reject, never promote.** There is no allow-list of
   "good" vendors. Anything not disqualified is `ungraded` — usable, no opinion.
3. **`REACPW_CLOCK_REF` outranks the heuristic.** A device whose name contains the
   designated substring is `operator-designated`.
4. **Measurement outranks everything above it.** The clock loop's filtered residual
   has a variance: sufficiently steady over a long tracking run promotes a
   reference to `good`; measurably wandering demotes it to `marginal`, whatever the
   badge says.

A `marginal` reference is still followed and loudly flagged rather than ejected —
ejecting it mid-run would reset the stability measurement and flap a live segment
on an opinion formed too soon.

**A driver whose clock has no name** is identified by its node instead. SPA's ALSA
PCM names its clock after the card number (`api.alsa.c-1`); a PCM opened by card ID
(`api.alsa.path = "hw:CODEC"`) leaves the name empty. reac-pw then reads the driver
node's properties and, for an ALSA PCM, grades it as
`api.alsa.<path>:<node.name>` (so an HDMI sink is still `unusable`). Any other
unnamed driver is refused as a reference, and a `reac-clock: ... graph clock
unnamed ... REFUSED` line names the node and its factory. Giving the driver a
`clock.name`, or opening the card by number (`hw:N`), avoids both.

Every knob above is also in `reac-pw --help` (the `environment` section of
`usage()` in `src/main.c`); keep the code, `usage()` and this file in sync when a
knob is added or removed.

## Discovered AND published, not just documented (2026-09-17)

*"We should be able to set them and keep them if needed, and announce them when
detected, so that we can manage them; autodetection does not mean obscurity, it's
discovery and publish."* (operator ruling). At start, before any of them is acted
on, the daemon prints one line per knob that is SET — `src/reac_knobs.c`'s
`g_reac_knobs` table, the same one `tests/test_reac_knob_table.c` checks against
this file:

```
reac-pw: S_KNOB_SET knob REAC_DEBUG=1 (env)
reac-pw: S_KNOB_SET knob REACPW_PACER_LEAD_US=3000 (env)
reac-pw: S_KNOB_SUMMARY knobs: 2 set, 26 default
```

An unset knob prints nothing — silence is the whole story of a default. `(cli)`
means `--set` or a named flag answered; `(env)` means the process environment did;
`(conf)` means `~/.config/reac-pw/reac-pw.env` or `~/.config/openmixer/reac.env` did
(`reac_conf_lookup`'s own layering, `RATE-AND-CLOCK-CONFIG.md`). Every knob in the
table is `conf_capable`: **libreac reads no environment of its own**
(`2026-09-17-tunables-api-and-shared-refusal-codes`, the libreac
side of this repo's own `2026-09-17-knobs-codes-and-test-ratchets` §6) — the eight
that used to be a bare `getenv` inside `reac_master.c`/`reac_pacer.c`/`reac_ifscan.c`
are resolved here (`reac_knobs_resolve`, same table, same cli>env>conf precedence)
and pushed into the library through `reac_*_tunables_set()` before the transport
starts (`push_libreac_tunables`, `main.c`). `REACPW_CLOCK_REF` — the one knob a
pointer-lifetime concern had kept env-only — is conf_capable too, since 2026-09-17:
`resolve_clock_ref()` resolves it once into a static buffer and
`reac_source_node.c` copies its own besides (matching `reac_sink_node.c`'s existing
pattern). `tests/test_reac_knob_table.c` fails when a knob the code reads is
missing from this file, or this file names one the code does not read.
