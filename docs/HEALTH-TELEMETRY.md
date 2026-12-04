# Health telemetry

reac-pw states its own transmit health in numbers, because a dropped-frame fault
on the wire raises no PipeWire xrun: the TX depth guard discards frames in one
step precisely so PipeWire never starves, so the graph looks healthy while audio
goes missing.

## What it emits

Node properties on the `reac-playback` node — the same doorway `reac.link-state`,
`reac.box-model`, `reac.master.state` and `reac.pace.source` already travel on.
Refreshed when a 10 s window closes; every value is a RATE over that window, not
a running total, so a consumer that misses updates loses resolution and nothing
else. The same window is also written to stderr as a `reac-health:` line.

| property | unit | meaning |
|---|---|---|
| `reac.health.drift-ppm` | ppm, signed | Transmit deficit: (nominal − emitted) / nominal. Positive means fewer frames reached the wire than the rate asks for, so the TX ring is growing toward a discard. |
| `reac.health.discard-fps` | frames/s | Frames the depth guard discarded. Nonzero means audio is being dropped right now. |
| `reac.health.discard-ms-per-s` | ms/s | The same loss restated as audible time per second. |
| `reac.health.tx-errors` | count | Cumulative `sendto()` failures — a frame built and never sent. |
| `reac.health.late-wakes` | count | Cumulative pacer slots that woke more than a full period late. |
| `reac.health.late-wakes-per-s` | 1/s | The same, as a rate. |
| `reac.health.catchup-slots-per-s` | 1/s | Overslept slots repaid on the deadline grid. |
| `reac.health.dropped-slots-per-s` | 1/s | Overslept slots abandoned because the debt exceeded the catch-up budget. |
| `reac.health.ring-frames` | frames | TX ring depth at the window's close. |
| `reac.health.ring-ms` | ms | The same depth as graph-to-wire latency. |
| `reac.health.rate-match-ppm` | ppm, or `n/a` | The correction PipeWire's resampler is applying, on both `reac-playback` and `reac-capture`: the ring's level loop output, stored only once `pw_stream_set_rate` accepted it, so it is never a figure nothing applies. In steady state it is the wire's rate against the graph clock. `n/a` means the link has no resampler to steer (or `REACPW_RATE_MATCH=0`), or that the master's pace holds the ring (`reac.health.pace-trim-ppm`), not zero correction. |
| `reac.health.pace-trim-ppm` | ppm, or `n/a` | **Master role, `reac-playback`.** The TX ring's trim on the pacer's period (`REACPW_PACER_TRIM`): what the level loop adds to the graph driver's held speed so that the wire runs at the graph's rate as the ring measures it. Positive asks the wire to run faster. In steady state it is the part of the boundary rate the feedforward does not carry, a few ppm. `n/a` while the TX ring does not steer the pace (no audio linked, a slave, following off, another reference designated). The health line prints it as `pace-trim <trim> ppm on ff <feedforward> (held <n>, clamped <n>)`, where `held` counts feedforward samples ignored as an excursion. |
| `reac.health.tx-underruns` | count | **Master role, `reac-playback`.** Cumulative pacer slots that found the TX ring empty BETWEEN two graph cycles that both carried audio. Each one sent a silent FILLER frame under an unbroken counter: 12 samples per channel of the graph's audio replaced by silence, which no counter downstream of this daemon can see. An unlinked sink underruns on every slot by design, and that is not counted; a gap of more than 1 s between two fed cycles is a relink and is not charged either. The health line carries the window's count and the total, and a window with any prints one more line naming them. Anything above 0 is audio lost before the wire (reac-pw#160). Where the pace holds the TX ring (`reac.health.pace-trim-ppm`), audio starting into an empty ring, or a ring that ran dry under audio (a graph stall), is brought straight back to its setpoint with silent frames ahead of the next cycle's audio, so the silence lands in one block where the audio had already stopped instead of as a filler every few seconds while the slow trim refills it; the health line counts those as `primed`. |
| `reac.health.launch-miss-per-s` | 1/s, or `n/a` | **ETF only.** Frames the etf qdisc would not launch, from the kernel's own drop counter over `RTM_GETQDISC`. This is the ETF backend's transmit fault: a frame whose launch time had already passed when it reached the qdisc. `n/a` on the thread backend (no qdisc) and when the dump could not be made — never 0, which would read as "nothing was dropped". |
| `reac.health.qdisc-drops` | count, or `n/a` | **ETF only.** The same counter, cumulative, for differencing by hand. |
| `reac.health.wake-late-us` | µs, or `n/a` | **ETF only.** An upper bound on the worst single WAKE lateness in the window (the debt in slots × the slot period). Harmless while it stays under the lead. |
| `reac.health.wake-lead-us` | µs, or `n/a` | **ETF only.** The lead this segment is running — the budget the figure above is spent against, carried beside it so a consumer never has to know the default to read it. |
| `reac.health.rt-bad-buffers` | count | Cumulative process cycles in which the stream buffer was not what the realtime callback needs: a missing plane, a plane with no data or chunk pointer, or a plane shorter than the cycle. A bad plane is silent and the other planes play; a buffer with no planes at all costs the cycle. Published on the playback node and on the capture node, each counting its own; stamped when it moves, `0` once at start. Anything above 0 is a fault report. |
| `reac.health.rt-dropped-frames` | count | Cumulative audio frames (samples per channel) the realtime callback staged and the ring behind it refused: a short write into the slave's upstream ring, or a pacer submit that found its frame ring full (12 frames per refused packet). Published on the playback node only; stamped when it moves, `0` once at start. Anything above 0 is audio that was lost on the way to the wire. |

The alarm to watch is `discard-fps > 0` — the only signal that audio is actually
being lost. `drift-ppm` is the leading indicator: discards follow it
deterministically at `drift_ppm × fps / 1e6` frames per second.

## `late-wakes` under ETF is the THREAD'S WAKE, not the wire

On the **thread** backend the pacer's wake IS the egress instant, so a late wake is a late
frame and the stderr line says what it always said:

```
… | late 10.20/s (catchup 10.20/s, dropped 0.00/s, worst debt 7 slots) | … | pacer thread
```

On the **etf** backend the thread sleeps to `launch − lead` (2500 µs by default), stamps an
absolute launch time, and the KERNEL releases the frame at that instant. Everything the
thread does inside the lead is invisible to the wire, so `late-wakes` measures the thread
and says nothing about what left. Measured in one namespace under one load: the thread
arm's wire carried 12.1 µs of interval stddev and 208 intervals over 1.5× nominal, the etf
arm's 1.4 µs and 6 — and both reported 10–13 late/s. The desk's own capture put the ratio
near 300×.

So under ETF the line reports the figure that moves, and the wake lateness beside it with
the budget it is spent against:

```
… | launch-miss 0.10/s (qdisc drops 5) | wake-late 13.50/s (worst 6 slots, under 750 us
  of a 2500 us lead; re-base 0.00/s) | … | pacer etf
```

* **`launch-miss`** is the alarm. It is the kernel's count, not ours.
* **`wake-late`** is a health figure about the host, not about the wire. It matters only
  as it approaches the lead — raise `REACPW_PACER_LEAD_US`, or find what is preempting the
  pacer, if `worst … us` gets close to it.
* **`re-base`** is how often the debt exceeded the catch-up budget and the launch grid was
  re-based. Under ETF that budget is the lead less the qdisc `delta`, so a non-zero figure
  here means a stall the lead could not absorb.

`reac.health.late-wakes-per-s` still carries the wake figure on both backends; the ETF
rows above are what tell an operator whether it matters.
