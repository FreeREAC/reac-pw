// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* The master's pace trim (reac_pace_trim.h, reac-pw#160) against libreac's REAL clock
 * discipline (reac_clock_disc_*: the DLL, its slew and clamp, its 1024-slot tick), with
 * a model of the TX ring between them: the graph fills it at the card's rate, the wire
 * drains it at the rate the discipline's period gives, and the sink samples it before
 * each push, as on_process does.
 *
 *  - HOLD: the ring stays at its setpoint for two simulated hours at every REAC rate,
 *    for a card anywhere inside +-80 ppm of CLOCK_MONOTONIC, with a bias between the
 *    card's rate_diff and the boundary that only the trim can see. The red arm (the
 *    feedforward alone, no trim) lets that bias walk the ring out of its band.
 *  - EXCURSION: PipeWire's DLL resets after a card xrun and reports tens of ppm for a few
 *    seconds while the card did not move. The held feedforward keeps the wire within a
 *    few ppm of the card through it, and the ring never runs dry. The red arm (no hold)
 *    swings the wire by tens of ppm.
 *  - CROSS-RATE: a 192 kHz graph into a 96 kHz wire holds the same way (the ring counts
 *    wire frames; the graph's samples arrive at half the count).
 *  - The feedforward's contract (prime, hold, re-acquire, refusals), the gate's truth
 *    table, and the bound. */
#include "reac_pace_trim.h"

#include <reac/reac_clock.h>
#include <reac/reac_role.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

#define SLOT_SAMPLES 12.0
#define TICK_SLOTS   1024      /* REAC_CLOCK_TICK_SLOTS: one discipline evaluation */

struct arm {
	double wire_hz;           /* the REAC rate */
	double graph_hz;          /* the graph's rate (== wire_hz, or 2x across a change) */
	double quantum;           /* graph frames per cycle */
	double card_ppm;          /* the card against CLOCK_MONOTONIC */
	double bias_ppm;          /* rate_diff minus the card's true rate */
	double seconds;
	int    trim;              /* 0 = red arm: feedforward only */
	int    hold;              /* 0 = red arm: the raw rate_diff, no hold */
	double excursion_at;      /* > 0: PipeWire's DLL resets here */
	double skip_quanta;       /* graph quanta lost at the excursion */
};

struct result {
	double max_dev_late;      /* |fill - setpoint| after the settle, wire samples */
	double min_fill;          /* lowest fill seen after the settle, wire samples */
	double max_wire_dev;      /* |wire - card| during the excursion window, ppm */
	double setpoint;
	uint32_t clamped, holds;
};

static struct result run(const struct arm *a, double settle_s)
{
	struct reac_pace_trim t;
	memset(&t, 0, sizeof t);
	struct reac_clock_disc disc;
	const double fps = a->wire_hz / SLOT_SAMPLES;
	const long nominal_ns = (long)llround(1e9 / fps);
	reac_clock_disc_init(&disc, REAC_ROLE_MASTER, nominal_ns);

	struct result r = { .min_fill = 1e18 };
	const double ratio = a->wire_hz / a->graph_hz;   /* wire samples per graph sample */
	const double burst = a->quantum * ratio;         /* wire samples pushed per cycle */
	const double setpoint = 2.0 * floor(burst / SLOT_SAMPLES) * SLOT_SAMPLES;
	r.setpoint = setpoint;
	double fill = setpoint;
	double published = 0.0, wire_ppm = 0.0;
	double slot_clock = 0.0;                          /* slots since the last tick */
	uint64_t now = 1000000000ull;
	const double dt_mono = a->quantum / (a->graph_hz * (1.0 + a->card_ppm * 1e-6));
	int skipped = 0;
	uint64_t lcg = 12345;
	for (double tm = 0.0; tm < a->seconds; tm += dt_mono) {
		now += (uint64_t)llround(dt_mono * 1e9);
		/* What PipeWire's DLL says about the card this cycle. */
		/* One cycle's rate_diff scatters by tens of ppm around the card (omx); a
		 * deterministic +-30 ppm uniform scatter here. */
		lcg = lcg * 6364136223846793005ull + 1442695040888963407ull;
		double raw = a->card_ppm + a->bias_ppm +
		             60.0 * ((double)(lcg >> 11) / 9007199254740992.0 - 0.5);
		int in_exc = a->excursion_at > 0 && tm >= a->excursion_at &&
		             tm < a->excursion_at + 6.0;
		if (in_exc)
			raw += 70.0 * exp(-(tm - a->excursion_at) / 2.0);   /* the DLL's reset */
		if (a->excursion_at > 0 && tm >= a->excursion_at && !skipped) {
			fill -= a->skip_quanta * burst;                     /* the cycles lost */
			if (fill < 0)
				fill = 0;
			skipped = 1;
		}
		/* THE SINK: sample before the push, publish ff + trim. */
		double ff = a->hold ? reac_ff_hold_step(&t.ff, raw, now) : raw;
		double trim = a->trim ? reac_pace_trim_step(&t, floor(fill / SLOT_SAMPLES) *
		                                            SLOT_SAMPLES, setpoint, a->wire_hz, now)
		                      : 0.0;
		CHK(fabs(trim) <= REAC_PACE_TRIM_MAX_PPM);
		published = ff + trim;
		fill += burst;
		/* THE PACER: it drains at its period for one graph cycle, evaluating the
		 * discipline every TICK_SLOTS slots on the newest published sample. */
		double slots = dt_mono * fps * (1.0 + wire_ppm * 1e-6);
		fill -= slots * SLOT_SAMPLES;
		slot_clock += slots;
		while (slot_clock >= TICK_SLOTS) {
			slot_clock -= TICK_SLOTS;
			reac_clock_disc_update(&disc, REAC_CLOCK_AVAIL_GRAPH, published, 1);
			long per = reac_clock_disc_period_ns(&disc);
			wire_ppm = ((double)nominal_ns / (double)per - 1.0) * 1e6;
			/* The period is whole nanoseconds; the model keeps the DLL's exact rate
			 * so a 250 us period's 4 ppm quantisation does not read as loop noise. */
			wire_ppm = reac_dll_applied_ppm(&disc.dll);
		}
		if (tm > settle_s) {
			double dev = fabs(fill - setpoint);
			if (!(a->excursion_at > 0 && tm >= a->excursion_at) && dev > r.max_dev_late)
				r.max_dev_late = dev;
			if (fill < r.min_fill)
				r.min_fill = fill;
		}
		if (in_exc && fabs(wire_ppm - a->card_ppm) > r.max_wire_dev)
			r.max_wire_dev = fabs(wire_ppm - a->card_ppm);
	}
	r.clamped = t.loop.clamped;
	r.holds = t.ff.holds;
	return r;
}

static void test_holds(void)
{
	const double rates[] = { 44100, 48000, 88200, 96000 };
	const double cards[] = { -80, -47.6, 0, 3.1, 61.4, 80 };
	for (size_t i = 0; i < sizeof rates / sizeof rates[0]; i++)
		for (size_t k = 0; k < sizeof cards / sizeof cards[0]; k++) {
			struct arm a = { .wire_hz = rates[i], .graph_hz = rates[i], .quantum = 256,
			                 .card_ppm = cards[k], .bias_ppm = 4.0, .seconds = 7200,
			                 .trim = 1, .hold = 1 };
			struct result r = run(&a, 900);
			/* Held: within one packet and a half of the setpoint, never dry, never
			 * clamped once settled. */
			if (r.max_dev_late > 18.0 || r.min_fill <= 0 || r.clamped)
				fprintf(stderr, "  rate %.0f card %+.1f: dev %.1f min %.1f clamped %u\n",
				        rates[i], cards[k], r.max_dev_late, r.min_fill, r.clamped);
			CHK(r.max_dev_late <= 18.0);
			CHK(r.min_fill > 0);
			CHK(r.clamped == 0);
		}
	/* RED ARM: the feedforward alone. The 4 ppm the card's DLL does not see walks the
	 * ring 4 ppm x 2 h = 28.8 ms away; the trim is what holds it. */
	struct arm red = { .wire_hz = 48000, .graph_hz = 48000, .quantum = 256,
	                   .card_ppm = -47.6, .bias_ppm = 4.0, .seconds = 7200,
	                   .trim = 0, .hold = 1 };
	struct result rr = run(&red, 900);
	CHK(rr.max_dev_late > 500.0);
}

static void test_cross_rate(void)
{
	/* A 192 kHz graph into a 96 kHz wire: the sink's resampler cannot be steered there
	 * (PipeWire 1.6.11's split-mode converter drops blocks under a moving ratio), so the
	 * pace is the only thing that can hold this ring. */
	struct arm a = { .wire_hz = 96000, .graph_hz = 192000, .quantum = 256,
	                 .card_ppm = 61.4, .bias_ppm = -3.0, .seconds = 3600,
	                 .trim = 1, .hold = 1 };
	struct result r = run(&a, 900);
	CHK(r.max_dev_late <= 18.0);
	CHK(r.min_fill > 0);
}

static void test_excursion(void)
{
	/* The omx 2026-12-04 event, in its two halves. First the reading: PipeWire's DLL
	 * resets after a card xrun and reads +70 ppm decaying over seconds, while the card
	 * did not move. */
	struct arm a = { .wire_hz = 48000, .graph_hz = 48000, .quantum = 256,
	                 .card_ppm = -47.6, .bias_ppm = 0.0, .seconds = 1800,
	                 .trim = 1, .hold = 1, .excursion_at = 900, .skip_quanta = 0 };
	struct result held = run(&a, 600);
	CHK(held.holds > 0);
	CHK(held.max_wire_dev < 8.0);           /* the wire follows the card, not the reset */
	CHK(held.min_fill > 0);
	/* RED ARM: the raw rate_diff swings the wire by tens of ppm (measured: ~30). */
	a.hold = 0;
	struct result raw = run(&a, 600);
	CHK(raw.max_wire_dev > 20.0);
	if (held.max_wire_dev >= 8.0 || raw.max_wire_dev <= 20.0)
		fprintf(stderr, "  excursion: held %.1f ppm, raw %.1f ppm\n",
		        held.max_wire_dev, raw.max_wire_dev);
	/* Then the loss: the graph skipped a quantum. Those samples are gone (they were never
	 * produced); what the pace owes is to refill the ring without running it dry, inside
	 * the trim's bound, and to be back in the band within ten minutes. */
	struct arm b = a;
	b.hold = 1;
	b.skip_quanta = 1;
	b.seconds = 900 + 600;
	struct result loss = run(&b, 600);
	CHK(loss.min_fill > 0);
	CHK(loss.max_wire_dev <= REAC_PACE_TRIM_MAX_PPM + 1.0);
	struct arm c = b;
	c.seconds = 900 + 1200;
	c.excursion_at = 300;            /* the same event, then 30 min to settle */
	struct result after = run(&c, 900);
	CHK(after.max_dev_late <= 18.0);
	if (loss.min_fill <= 0 || after.max_dev_late > 18.0)
		fprintf(stderr, "  loss: min fill %.1f, dev after %.1f\n", loss.min_fill,
		        after.max_dev_late);
}

static void test_ff_contract(void)
{
	struct reac_ff_hold f;
	memset(&f, 0, sizeof f);
	uint64_t t = 5000000000ull;
	const uint64_t cyc = 5333333ull;                         /* 256 at 48 kHz */
	CHK(reac_ff_hold_step(&f, -107.0, t) == -107.0);        /* primes on a first guess */
	/* Settling: it follows the short average at once, and holds nothing. */
	double v = 0.0;
	for (int i = 0; i < 3000; i++) {                       /* 16 s */
		t += cyc;
		v = reac_ff_hold_step(&f, -48.0, t);
	}
	CHK(fabs(v + 48.0) < 0.5);
	CHK(f.holds == 0);
	for (int i = 0; i < 2000; i++) {
		t += cyc;
		v = reac_ff_hold_step(&f, -48.0, t);
	}
	/* Settled: a DLL reset reading +70 for 5 s moves it by the slew bound at most. */
	double before = v;
	for (int i = 0; i < 1000; i++) {
		t += cyc;
		v = reac_ff_hold_step(&f, before + 70.0, t);
	}
	CHK(f.holds > 0);
	CHK(v - before <= REAC_FF_SLEW_PPM_S * 5.4);
	CHK(reac_ff_hold_step(&f, NAN, t + 1) == v);            /* refused */
	CHK(reac_ff_hold_step(&f, 0.0, t - 1) == v);            /* time backwards: refused */
	/* After the reset it comes back to the card, and a real drift of 0.1 ppm/s is then
	 * followed without the bound. */
	for (int i = 0; i < 12000; i++) {                      /* 64 s */
		t += cyc;
		v = reac_ff_hold_step(&f, before, t);
	}
	CHK(fabs(v - before) < 0.05);
	uint32_t h = f.holds;
	double raw = v;
	for (int i = 0; i < 10000; i++) {
		t += cyc;
		raw += 0.1 * 0.005333333;
		v = reac_ff_hold_step(&f, raw, t);
	}
	CHK(f.holds == h);
	CHK(fabs(v - raw) < 1.0);
	CHK(reac_ff_hold_step(NULL, 1.0, t) == 0.0);
}

static void test_gate(void)
{
	/* master following knobs audio freewheel admitted host_timed designated_elsewhere */
	CHK(reac_pace_trim_want(1, 1, 1, 1, 0, 1, 0, 0) == 1);   /* a card */
	CHK(reac_pace_trim_want(1, 1, 1, 1, 0, 0, 1, 0) == 1);   /* the Dummy-Driver */
	CHK(reac_pace_trim_want(0, 1, 1, 1, 0, 1, 0, 0) == 0);   /* a slave */
	CHK(reac_pace_trim_want(1, 0, 1, 1, 0, 1, 0, 0) == 0);   /* CLOCK_FOLLOW=0 */
	CHK(reac_pace_trim_want(1, 1, 0, 1, 0, 1, 0, 0) == 0);   /* a knob off */
	CHK(reac_pace_trim_want(1, 1, 1, 0, 0, 1, 0, 0) == 0);   /* no audio */
	CHK(reac_pace_trim_want(1, 1, 1, 1, 1, 1, 0, 0) == 0);   /* freewheel */
	CHK(reac_pace_trim_want(1, 1, 1, 1, 0, 0, 0, 0) == 0);   /* a refused driver */
	CHK(reac_pace_trim_want(1, 1, 1, 1, 0, 1, 0, 1) == 0);   /* another is designated */
}

static void test_bound(void)
{
	struct reac_pace_trim t;
	memset(&t, 0, sizeof t);
	uint64_t now = 1000000000ull;
	double v = 0.0;
	/* A ring pinned far above its setpoint for a minute asks for the bound, no more,
	 * and counts it; the integrator does not wind past it. */
	for (int i = 0; i < 12000; i++) {
		now += 5333333ull;
		v = reac_pace_trim_step(&t, 4000.0, 504.0, 48000.0, now);
		CHK(fabs(v) <= REAC_PACE_TRIM_MAX_PPM);
	}
	CHK(v == REAC_PACE_TRIM_MAX_PPM);           /* positive: a filling ring speeds the wire */
	CHK(t.loop.clamped > 0);
	CHK(fabs(t.loop.integ_ppm) <= REAC_PACE_TRIM_MAX_PPM);
	CHK(reac_pace_trim_step(NULL, 1, 1, 1, 1) == 0.0);
	/* The resampler's loop keeps its own, wider bound. */
	struct reac_fill_loop l;
	memset(&l, 0, sizeof l);
	now = 1000000000ull;
	for (int i = 0; i < 12000; i++) {
		now += 5333333ull;
		v = reac_fill_loop_step(&l, 40000.0, 504.0, 48000.0, now);
	}
	CHK(v == REAC_RATE_MATCH_MAX_PPM);
}

int main(void)
{
	test_gate();
	test_ff_contract();
	test_bound();
	test_holds();
	test_cross_rate();
	test_excursion();
	if (fails) {
		fprintf(stderr, "test_reac_pace_trim: %d FAILED\n", fails);
		return 1;
	}
	printf("ok: the master's TX ring is held by its own pace through libreac's discipline "
	       "(2 h per rate x card, cross-rate too), a DLL reset is held, the trim is bounded "
	       "and counted, and the gate opens only where the pace is ours to set\n");
	return 0;
}
