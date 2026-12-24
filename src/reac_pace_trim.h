// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* THE MASTER HOLDS ITS TX RING WITH THE WIRE'S OWN PACE, not with a resampler
 * (reac-pw#160, #163). Header-only and pure apart from the atomics the two nodes share:
 * no PipeWire, no clock read, no allocation, no logging, so a test drives the exact
 * functions the sink's process callback calls.
 *
 * WHY. In the master role this daemon GENERATES the wire's pace. Holding the TX ring by
 * resampling the graph's audio into it (reac-pw#157/#158) works, but it resamples: the
 * audio is no longer bit-exact across the graph->wire boundary (measured THD+N median
 * -109 dB against the 24-bit floor). The pace is ours to set, so the ring is held by
 * setting it: the pacer's period follows the GRAPH, measured where it meets the wire.
 * The samples cross the boundary untouched, and the box, slaved to our pace, returns its
 * inputs at the graph's rate too, so the capture node's RX ring holds with it.
 *
 * WHAT IS PUBLISHED. The pacer's clock discipline (libreac reac_clock.h) takes a ppm
 * sample per reference and slews its period to it. In this mode the sink publishes the
 * GRAPH reference as
 *
 *     ff + trim
 *
 *   ff    the graph driver's own speed against CLOCK_MONOTONIC (spa_io_clock.rate_diff,
 *         PipeWire's DLL), smoothed and HELD through an excursion (reac_ff_hold_step).
 *         Zero for a graph the host clock times (the Dummy-Driver): that graph runs on
 *         the pacer's own clock already.
 *   trim  the TX ring's level loop (reac_rate_match.h's PI, bounded here at
 *         REAC_PACE_TRIM_MAX_PPM): positive while the ring fills, which asks the wire to
 *         run faster. Its integrator learns whatever ff leaves over.
 *
 * Resampling stays where the wire cannot be steered: the slave role (a foreign master
 * owns the pace), a link whose graph and wire rates differ on the capture side, and a
 * master that does not follow a clock at all (REACPW_CLOCK_FOLLOW=0). */
#ifndef REAC_PACE_TRIM_H
#define REAC_PACE_TRIM_H

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>

#include "reac_rate_match.h"

/* REACPW_PACER_TRIM's default: ON. =0 keeps the #157 resampler on the master's TX ring
 * (the A/B arm, and the escape hatch). */
#define REAC_PACE_TRIM_DEFAULT  1

/* Bound on the trim, in ppm. The pacer's discipline clamps what it APPLIES at
 * REAC_DLL_MAX_PPM (200); a card sits inside +-60 of CLOCK_MONOTONIC, so +-120 of trim on
 * top of it stays inside the discipline's clamp, where the loop's own anti-windup can see
 * it. A REAC box slaved to us tracks a pace step of that size (a REAC frame period
 * moves by 30 ns) and it is 0.2 cent of pitch. A clamp is counted on the health line. */
#define REAC_PACE_TRIM_MAX_PPM  120.0

/* THE FEEDFORWARD, AND ITS HOLD.
 *
 * PipeWire's rate_diff is DLL-filtered, but one cycle's value still scatters by tens of
 * ppm around the card's rate, its DLL takes tens of seconds to converge after the graph
 * starts (omx 2026-12-04, 48 kHz, USB CODEC: -107 then +43 ppm in the first 20 s against
 * a card at -48), and an xrun of the driving card resets it, after which it reports tens
 * of ppm for a few seconds (the same day: the pacer's lock dropped to "acquiring" and its
 * health drift went from +50 to +122 ppm in one window while the graph lost two quanta).
 * Nothing about the card's crystal moved in those seconds; following the DLL there is
 * following its reset.
 *
 * So the feedforward is a short average of rate_diff (REAC_FF_PRE_TAU_S, which takes the
 * per-cycle scatter out) followed by a long one (REAC_FF_TAU_S) whose step is BOUNDED: it
 * may move at most REAC_FF_SLEW_PPM_S per second. A crystal drifts by ppm per minute,
 * which this follows with room to spare and never touches the bound; a DLL's reset (a
 * short average more than REAC_FF_TAU_S x REAC_FF_SLEW_PPM_S = 4 ppm away) meets the
 * bound and moves it by a ppm or two before the reset is over, which is the "hold the
 * last good rate" the excursion needs, without a verdict on when it ended. Each cycle the
 * bound held back is counted, so a count that moves is an excursion. For the first
 * REAC_FF_SETTLE_S after the first sample the bound is off, so a feedforward primed on
 * the DLL's first guess does not take minutes to unlearn it. Either way the trim's
 * integrator absorbs what the feedforward does not carry, so the bound can never leave a
 * ring drifting, only make it drift more slowly. */
#define REAC_FF_PRE_TAU_S        1.0
#define REAC_FF_TAU_S            8.0
#define REAC_FF_SETTLE_S        20.0
#define REAC_FF_SLEW_PPM_S       0.5

struct reac_ff_hold {
	double   ppm;            /* the feedforward                                       */
	double   pre;            /* the short average of the raw samples                 */
	uint64_t first_ns;       /* graph time of the first sample; 0 = unprimed         */
	uint64_t last_ns;        /* graph time of the last sample                        */
	uint32_t holds;          /* cycles the slew bound held back, cumulative           */
};

/* Feed one rate_diff sample (already as ppm). Returns the feedforward to publish.
 *
 * pre:  now_ns is the graph's monotonic cycle time.
 * post: a non-finite sample, or one whose time runs backwards, changes nothing and returns
 *       f->ppm. The first sample primes and is returned. Until REAC_FF_SETTLE_S after it
 *       the result is the short average; after that it follows the short average over
 *       REAC_FF_TAU_S, moving by at most REAC_FF_SLEW_PPM_S * dt per sample, and a sample
 *       whose move was bounded counts in f->holds. */
static inline double reac_ff_hold_step(struct reac_ff_hold *f, double raw_ppm, uint64_t now_ns)
{
	if (!f)
		return 0.0;
	if (!isfinite(raw_ppm) || (f->first_ns && now_ns < f->last_ns))
		return f->ppm;
	if (!f->first_ns) {
		f->ppm = f->pre = raw_ppm;
		f->first_ns = f->last_ns = now_ns;
		return f->ppm;
	}
	double dt = (double)(now_ns - f->last_ns) * 1e-9;
	f->last_ns = now_ns;
	f->pre += (raw_ppm - f->pre) * (dt / (REAC_FF_PRE_TAU_S + dt));
	if ((double)(now_ns - f->first_ns) * 1e-9 < REAC_FF_SETTLE_S) {
		f->ppm = f->pre;                         /* still converging: no bound yet */
		return f->ppm;
	}
	double step = (f->pre - f->ppm) * (dt / (REAC_FF_TAU_S + dt));
	double lim = REAC_FF_SLEW_PPM_S * dt;
	if (step > lim || step < -lim) {
		f->holds++;
		step = step > 0 ? lim : -lim;            /* HOLD near the last good rate */
	}
	f->ppm += step;
	return f->ppm;
}

/* What the two nodes of one master segment share. The sink owns it (RT writer); the
 * capture node reads `engaged` to know that the GRAPH reference is the sink's to publish
 * and that its RX ring is held by the pace, not by its resampler. */
struct reac_pace_trim {
	_Atomic int      engaged;     /* 1 = the TX ring is steering the pacer right now  */
	_Atomic int      milli_ppm;   /* the trim last published, ppm * 1000              */
	_Atomic int      ff_milli;    /* the feedforward last published, ppm * 1000       */
	_Atomic uint32_t clamped;     /* trim samples pinned at +-REAC_PACE_TRIM_MAX_PPM  */
	_Atomic uint32_t holds;       /* feedforward cycles the slew bound held back      */
	/* RT-owned by the sink's process callback. */
	struct reac_fill_loop loop;
	struct reac_ff_hold   ff;
};

/* Does the TX ring steer the pacer this cycle? Pure, so the gate is tested as written.
 *
 *   master        the sink feeds a pacer (not a slave's upstream ring)
 *   following     the pacer's clock discipline is on (REACPW_CLOCK_FOLLOW)
 *   knobs         neither REACPW_RATE_MATCH=0 nor REACPW_PACER_TRIM=0
 *   audio         this cycle carried audio: an unlinked sink's ring is empty by design
 *   graph         the graph is running (not freewheeling) and its driver is either a
 *                 hardware clock the discipline admits (admitted != 0) or one the host
 *                 clock times (host_timed != 0), whose speed IS the pacer's own
 *   designation   the operator did not designate some OTHER device as the reference
 *                 (designated_elsewhere == 0): a stagebox fed from a house clock must
 *                 keep the pace, and then the ring needs the resampler.
 *
 * post: 1 only when every condition holds. */
static inline int reac_pace_trim_want(int master, int following, int knobs_on, int audio,
                                      int freewheel, int admitted, int host_timed,
                                      int designated_elsewhere)
{
	return master && following && knobs_on && audio && !freewheel &&
	       (admitted || host_timed) && !designated_elsewhere;
}

/* One trim step on the TX ring's fill, bounded at REAC_PACE_TRIM_MAX_PPM. Returns the
 * ppm to ADD to the feedforward: positive while the ring fills (the graph outruns the
 * wire, so the wire must run faster - the discipline's own sign: a positive sample means
 * the reference runs fast and the period shortens).
 *
 * pre/post: reac_fill_loop_step_bounded's, with lim = REAC_PACE_TRIM_MAX_PPM. */
static inline double reac_pace_trim_step(struct reac_pace_trim *t, double fill_frames,
                                         double setpoint_frames, double rate_hz,
                                         uint64_t now_ns)
{
	if (!t)
		return 0.0;
	return reac_fill_loop_step_bounded(&t->loop, fill_frames, setpoint_frames, rate_hz,
	                                   now_ns, REAC_PACE_TRIM_MAX_PPM);
}

#endif /* REAC_PACE_TRIM_H */
