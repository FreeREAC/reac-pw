// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* The resampler-rate arithmetic both nodes hand PipeWire on the RT thread: a ring's
 * fill in, the ratio for pw_stream_set_rate out. Header-only and pure (no PipeWire, no
 * clock read, no allocation, no logging) so a test can drive the exact function the
 * process callbacks call.
 *
 * WHAT IS MEASURED, AND AGAINST WHAT (reac-pw#157). Each node sits on a ring with the
 * WIRE on one side and the GRAPH on the other: the sink's TX ring is filled by the graph
 * and drained by the pacer, the source's RX ring is filled by the wire and drained by the
 * graph. The ring's fill is therefore the integral of exactly one thing, the wire's rate
 * against the GRAPH clock, whatever either clock is doing against CLOCK_MONOTONIC. The
 * estimator this replaces read the box's counter slope against CLOCK_MONOTONIC, so on a
 * graph driven by a real card it read the CARD's offset (-47.7 ppm, sd 12) and not the
 * boundary's (about -2 ppm): steering with it would have pushed 48 ppm of error into the
 * resampler. The loop below closes on the fill, so its integrator IS the wire-vs-graph
 * rate, measured where it acts.
 *
 * WHAT IS APPLIED (reac-pw#158). A correction only reaches the resampler through
 * pw_stream_set_rate, which also sets SPA_IO_RATE_MATCH_FLAG_ACTIVE; audioconvert ignores
 * io_rate_match.rate while that flag is clear, and an equal-rate link then stays in
 * passthrough. Writing the area directly, as both nodes did, published a correction that
 * nothing applied. A node reports what this loop returned only after set_rate took it. */
#ifndef REAC_RATE_MATCH_H
#define REAC_RATE_MATCH_H

#include <math.h>
#include <stdint.h>

/* Bound on the correction handed to PipeWire's resampler, in ppm. ONE constant, read by
 * both nodes. A real crystal against another real crystal is inside +-200 ppm; 1000 ppm
 * leaves five times that for a box tier still acquiring, and anything beyond it is not a
 * clock to follow but a fault, which the clamp counter reports. (It was 5000 while the
 * sink's loop was proportional-only and sat near its limit: the bound then described the
 * loop's gain, not any clock.) */
#define REAC_RATE_MATCH_MAX_PPM  1000

/* REACPW_RATE_MATCH's default, read by both nodes: ON. A ring that nothing holds at the
 * clock boundary runs dry or overflows on a schedule set by the two clocks (reac-pw#157:
 * the box return's RX ring lost 2.5 ppm and would have run dry in about 95 minutes while
 * the pacer followed the graph). =0 opts out and leaves each ring to its trim or guard. */
#define REAC_RATE_MATCH_DEFAULT  1

/* The loop's shape: natural frequency 0.003 Hz, critically damped, on a fill smoothed over
 * REAC_FILL_TAU_S. A 1 ms fill error asks for 38 ppm; a 50 ppm step is absorbed by the
 * integrator in about five minutes while the fill moves about a millisecond. It is slow
 * ON PURPOSE: every ppm of loop noise is frequency modulation of the audio, and the two
 * clocks it bridges move in ppm per minute. The first cut ran at 0.01 Hz on a 1 s
 * smoother and the RX ring's sampled fill (a packet-and-quantum sawtooth) walked the
 * applied rate by +-20 ppm on omx, ten times the drift it was absorbing. */
#define REAC_FILL_WN_RAD_S   (2.0 * 3.14159265358979323846 * 0.003)
#define REAC_FILL_KP_PPM_S   (2.0 * REAC_FILL_WN_RAD_S * 1e6)          /* ppm per s of error */
#define REAC_FILL_KI_PPM_S2  (REAC_FILL_WN_RAD_S * REAC_FILL_WN_RAD_S * 1e6)
#define REAC_FILL_TAU_S      4.0
/* A gap between two samples longer than this (a stall, a reconnect, a suspended node) is
 * not a step of the same loop: the smoother re-primes, the integrator keeps what it
 * learned. */
#define REAC_FILL_GAP_S      0.5

/* One ring's level loop. Zero-initialised is a valid, unprimed loop. RT-owned: its one
 * writer is the node's process callback; other threads read only what the node publishes
 * from it through its own atomics. */
struct reac_fill_loop {
	double   err_s;       /* smoothed fill error, seconds of audio (fill - setpoint) */
	double   integ_ppm;   /* the integral term: the measured wire-vs-graph rate, ppm */
	double   out_ppm;     /* the last correction returned */
	uint64_t last_ns;     /* graph time of the last sample; 0 = unprimed */
	uint32_t clamped;     /* samples whose output hit +-REAC_RATE_MATCH_MAX_PPM */
};

static inline double reac_fill_clamp(double v, double lim)
{
	return v > lim ? lim : (v < -lim ? -lim : v);
}

/* Feed one fill sample; returns the correction in ppm, POSITIVE when the ring is filling
 * (its producer outruns its consumer, so the resampler must take more input per output,
 * or the pacer must drain it faster).
 *
 * The SAME loop serves the master's pace trim (reac_pace_trim.h), whose actuator has a
 * narrower range: `lim` is the bound of whichever actuator the caller drives.
 *
 * pre:  fill_frames >= 0, setpoint_frames > 0, rate_hz > 0, lim > 0, all finite; now_ns
 *       is the graph's monotonic cycle time.
 * post: |return| <= lim and |l->integ_ppm| <= lim.
 *       A sample that breaks the precondition, or whose time runs backwards, changes
 *       nothing and returns l->out_ppm. The first sample, and the first after a gap
 *       longer than REAC_FILL_GAP_S, primes the smoother and returns the integrator
 *       alone, so a fresh loop asks for nothing it has not measured. */
static inline double reac_fill_loop_step_bounded(struct reac_fill_loop *l, double fill_frames,
                                                 double setpoint_frames, double rate_hz,
                                                 uint64_t now_ns, double lim)
{
	if (!l)
		return 0.0;
	if (!isfinite(lim) || lim <= 0.0)
		return l->out_ppm;
	if (!isfinite(fill_frames) || !isfinite(setpoint_frames) || !isfinite(rate_hz) ||
	    fill_frames < 0.0 || setpoint_frames <= 0.0 || rate_hz <= 0.0 ||
	    (l->last_ns && now_ns < l->last_ns))
		return l->out_ppm;
	double err = (fill_frames - setpoint_frames) / rate_hz;
	double dt = l->last_ns ? (double)(now_ns - l->last_ns) * 1e-9 : 0.0;
	l->last_ns = now_ns;
	if (dt <= 0.0 || dt > REAC_FILL_GAP_S) {
		l->err_s = err;                          /* (re)prime: no step to integrate */
		l->out_ppm = reac_fill_clamp(l->integ_ppm, lim);
		return l->out_ppm;
	}
	l->err_s += (err - l->err_s) * (dt / (REAC_FILL_TAU_S + dt));
	double p = REAC_FILL_KP_PPM_S * l->err_s;
	double integ = l->integ_ppm + REAC_FILL_KI_PPM_S2 * l->err_s * dt;
	double out = p + integ;
	/* Anti-windup: while the output is pinned the integrator may move back toward the
	 * range, never further into the clamp. */
	if (out > lim || out < -lim) {
		l->clamped++;
		if ((out > lim && integ > l->integ_ppm) || (out < -lim && integ < l->integ_ppm))
			integ = l->integ_ppm;
		out = reac_fill_clamp(out, lim);
	}
	l->integ_ppm = reac_fill_clamp(integ, lim);
	l->out_ppm = out;
	return out;
}

/* The resampler's loop: reac_fill_loop_step_bounded at +-REAC_RATE_MATCH_MAX_PPM. */
static inline double reac_fill_loop_step(struct reac_fill_loop *l, double fill_frames,
                                         double setpoint_frames, double rate_hz,
                                         uint64_t now_ns)
{
	return reac_fill_loop_step_bounded(l, fill_frames, setpoint_frames, rate_hz, now_ns,
	                                   (double)REAC_RATE_MATCH_MAX_PPM);
}

/* The ratio pw_stream_set_rate takes for a correction from reac_fill_loop_step. The SAME
 * mapping serves both directions, and the direction is MEASURED, not read off a name: on
 * PipeWire 1.6.11 a rate above 1 makes audioconvert take LESS input per output. So a
 * filling ring (positive ppm) gets a rate below 1 — the sink's resampler then delivers
 * fewer samples into the TX ring per graph cycle, and the source's takes more out of the
 * RX ring per cycle. The first build had it the other way round and both rings, on omx
 * with a real card, sat empty with each loop pinned at its bound (2026-12-04 smoke run):
 * the sign is what a hardware run proves, and the model in test_reac_rate_match.c
 * carries the measured direction.
 *
 * pre:  none (a non-finite ppm is refused to nominal).
 * post: 1 - MAX/1e6 <= return <= 1 + MAX/1e6, and a positive ppm gives a rate below 1. */
static inline double reac_rate_match_ratio(double ppm)
{
	if (!isfinite(ppm))
		return 1.0;
	return 1.0 - reac_fill_clamp(ppm, (double)REAC_RATE_MATCH_MAX_PPM) / 1e6;
}

#endif /* REAC_RATE_MATCH_H */
