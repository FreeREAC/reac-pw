// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* The level loop both nodes steer PipeWire's resampler with (reac_rate_match.h), driven
 * against a model of the ring it holds: the producer runs at the wire's rate, the
 * consumer at the graph's corrected by the loop's ratio, and the fill is what is left.
 *
 *  - reac-pw#157: the ring must HOLD its setpoint indefinitely for any real clock offset,
 *    at every REAC rate and quantum. Two simulated hours per case, with a packet-sized
 *    sawtooth on the sampled fill, and the integrator must read the offset itself (it is
 *    the wire-vs-graph estimate the node publishes).
 *  - reac-pw#158: the ratio handed to pw_stream_set_rate must move the ring the right
 *    way (a positive correction drains a filling ring) and stay inside the bound; a
 *    clock beyond the bound is pinned, counted, and does not wind the integrator up.
 *  - The contract's edges: refused samples change nothing, a gap re-primes without
 *    forgetting the integrator. */
#include "reac_rate_match.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

/* One ring under the loop. `offset_ppm` is the producer's rate against the consumer's
 * nominal (wire against graph). Each cycle the consumer takes `quantum` frames divided by
 * the ratio (a rate above 1 takes less input per output, as measured on PipeWire 1.6.11),
 * the producer adds
 * its share, and the loop samples the fill after the read, as the source node does, with
 * the 12-sample packet sawtooth the real ring shows on top. */
struct sim { double max_dev_late, final_integ; uint32_t clamped_late; };

static struct sim run(double rate_hz, double quantum, double offset_ppm, double seconds,
                      double settle_s, double start_fill)
{
	struct reac_fill_loop l;
	memset(&l, 0, sizeof l);
	struct sim r = { 0 };
	double fill = start_fill;
	const double setpoint = 2.0 * quantum;
	const double dt = quantum / rate_hz;
	uint64_t now = 1000000000ull;
	double t = 0.0, ppm = 0.0;
	for (long i = 0; t < seconds; i++, t += dt) {
		fill += quantum * (1.0 + offset_ppm * 1e-6) - quantum / reac_rate_match_ratio(ppm);
		if (fill < 0)
			fill = 0;
		double sampled = fill + 12.0 * (double)(i % 3) - 12.0;
		if (sampled < 0)
			sampled = 0;
		now += (uint64_t)(dt * 1e9);
		ppm = reac_fill_loop_step(&l, sampled, setpoint, rate_hz, now);
		CHK(fabs(ppm) <= REAC_RATE_MATCH_MAX_PPM);
		CHK(fabs(l.integ_ppm) <= REAC_RATE_MATCH_MAX_PPM);
		if (t <= settle_s)
			r.clamped_late = l.clamped;
		else if (fabs(fill - setpoint) > r.max_dev_late)
			r.max_dev_late = fabs(fill - setpoint);
	}
	r.final_integ = l.integ_ppm;
	r.clamped_late = l.clamped - r.clamped_late;   /* a start far off may pin; held may not */
	return r;
}

int main(void)
{
	/* #158: the ratio's sign and bound. The sign is the one measured on PipeWire 1.6.11
	 * (a rate above 1 takes less input per output), so a filling ring gets a rate below 1. */
	CHK(reac_rate_match_ratio(10.0) < 1.0);
	CHK(reac_rate_match_ratio(-10.0) > 1.0);
	CHK(fabs(reac_rate_match_ratio(1e9) - (1.0 - REAC_RATE_MATCH_MAX_PPM / 1e6)) < 1e-15);
	CHK(fabs(reac_rate_match_ratio(-1e9) - (1.0 + REAC_RATE_MATCH_MAX_PPM / 1e6)) < 1e-15);
	CHK(reac_rate_match_ratio(NAN) == 1.0);
	CHK(reac_rate_match_ratio(INFINITY) == 1.0);

	/* #157: the ring holds for every REAC rate and the per-cycle frame counts a 256
	 * quantum at a 48/96/192 kHz graph asks of it, at every offset a real clock pair shows
	 * (the measured 1-3 ppm follow residual, the -2.5 ppm return, the +54 ppm dummy arm,
	 * a 200 ppm worst crystal), for two simulated hours each. */
	const double rates[] = { 44100, 48000, 96000 };
	const double quanta[] = { 64, 128, 256, 512 };
	const double offsets[] = { -200, -54, -2.5, 0, 1, 3, 54, 200 };
	for (size_t a = 0; a < sizeof rates / sizeof rates[0]; a++)
	for (size_t b = 0; b < sizeof quanta / sizeof quanta[0]; b++)
	for (size_t c = 0; c < sizeof offsets / sizeof offsets[0]; c++) {
		struct sim s = run(rates[a], quanta[b], offsets[c], 7200.0, 600.0, 3.0 * quanta[b]);
		if (s.max_dev_late > 16.0 || fabs(s.final_integ - offsets[c]) >= 0.5)
			fprintf(stderr, "rate %.0f q %.0f offset %+.1f: late deviation %.2f frames, "
			        "integrator %+.3f ppm\n", rates[a], quanta[b], offsets[c],
			        s.max_dev_late, s.final_integ);
		CHK(s.max_dev_late <= 16.0);                  /* held, inside the sawtooth */
		CHK(fabs(s.final_integ - offsets[c]) < 0.5);  /* the integrator reads the offset */
		CHK(s.clamped_late == 0);
	}

	/* RED ARM: the same model with nothing applied walks away at the offset's own rate.
	 * -2.5 ppm at 48 kHz takes the 2026-12-04 return ring's 700 frames to zero in about
	 * 97 minutes. If this did not run dry the rows above would prove nothing. */
	{
		double fill = 700.0, t = 0.0;
		while (fill > 0 && t < 7200.0) {
			fill -= 48000.0 * 2.5e-6;
			t += 1.0;
		}
		CHK(fill <= 0 && t > 5500.0 && t < 6000.0);
	}

	/* A clock beyond the bound: pinned, counted, and no wind-up. After the offset goes
	 * away the loop must come back to nominal and the ring to its setpoint. */
	{
		struct reac_fill_loop l;
		memset(&l, 0, sizeof l);
		double fill = 512.0, ppm = 0.0;
		uint64_t now = 1;
		for (int i = 0; i < 187 * 120; i++) {           /* 2 min at +3000 ppm */
			fill += 256.0 * (1.0 + 3000e-6) - 256.0 / reac_rate_match_ratio(ppm);
			now += 5333333;
			ppm = reac_fill_loop_step(&l, fill, 512.0, 48000.0, now);
		}
		CHK(l.clamped > 0);
		CHK(ppm == REAC_RATE_MATCH_MAX_PPM);
		CHK(l.integ_ppm <= REAC_RATE_MATCH_MAX_PPM);
		for (int i = 0; i < 187 * 1800; i++) {          /* then 30 min at 0 ppm */
			fill += 256.0 - 256.0 / reac_rate_match_ratio(ppm);
			if (fill < 0)
				fill = 0;
			now += 5333333;
			ppm = reac_fill_loop_step(&l, fill, 512.0, 48000.0, now);
		}
		CHK(fabs(ppm) < 1.0);
		CHK(fabs(fill - 512.0) < 2.0);
	}

	/* Contract edges. */
	{
		struct reac_fill_loop l;
		memset(&l, 0, sizeof l);
		CHK(reac_fill_loop_step(NULL, 1, 1, 48000, 1) == 0.0);
		/* the first sample primes and asks for nothing it has not measured */
		CHK(reac_fill_loop_step(&l, 900.0, 512.0, 48000.0, 1000) == 0.0);
		double p = reac_fill_loop_step(&l, 900.0, 512.0, 48000.0, 1000 + 5333333);
		CHK(p > 0.0);
		/* refused samples: nothing moves */
		struct reac_fill_loop before = l;
		CHK(reac_fill_loop_step(&l, NAN, 512.0, 48000.0, 2000000000ull) == p);
		CHK(reac_fill_loop_step(&l, -1.0, 512.0, 48000.0, 2000000000ull) == p);
		CHK(reac_fill_loop_step(&l, 900.0, 0.0, 48000.0, 2000000000ull) == p);
		CHK(reac_fill_loop_step(&l, 900.0, 512.0, 0.0, 2000000000ull) == p);
		CHK(reac_fill_loop_step(&l, 900.0, 512.0, 48000.0, 10) == p);   /* backwards */
		CHK(memcmp(&before, &l, sizeof l) == 0);
		/* a gap re-primes the smoother and keeps the integrator */
		l.integ_ppm = 7.0;
		CHK(reac_fill_loop_step(&l, 100.0, 512.0, 48000.0, l.last_ns + 2000000000ull) == 7.0);
		CHK(l.integ_ppm == 7.0);
	}

	if (fails) {
		fprintf(stderr, "test_reac_rate_match: %d FAILED\n", fails);
		return 1;
	}
	printf("OK: rings held at every rate/quantum/offset for 2 h, integrator reads the "
	       "offset, bound %d ppm pinned and counted without wind-up\n",
	       REAC_RATE_MATCH_MAX_PPM);
	return 0;
}
