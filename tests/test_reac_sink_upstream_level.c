// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* The level loop of a sink that feeds a slave's upstream ring. The loop steers PipeWire's
 * resampler by the depth of the ring behind the sink. On a master that is the pacer's
 * frame ring; on a segment another device masters there is no pacer, and the ring is the
 * upstream one. A loop that reads the wrong ring sees an empty one for ever, asks for the
 * most samples it may, and fills the ring that is really there until it drops audio.
 *
 * The loop is closed here in virtual time: the callback is the real one, the resampler
 * hands it as many samples as the ratio it was last given makes of a quantum, and the wire
 * takes samples at its own rate. argv[1] is that rate against the graph's, in ppm. */
#include "reac_sink_node.c"

#include <stdio.h>
#pragma GCC diagnostic ignored "-Wunused-function"
#include "rt_buffer_fixture.inc"

#define RATE     48000u
#define SECONDS  900u

int main(int argc, char **argv)
{
	if (argc != 2)
		return 2;
	double wire_ppm = atof(argv[1]);
	struct reac_sink_node *n = calloc(1, sizeof *n);
	struct spa_io_rate_match rm;
	struct reac_ring ring;
	struct spa_io_position p;
	if (!n || reac_ring_init(&ring, 4, RATE / 4) != 0)     /* main.c's size */
		return 2;
	memset(&rm, 0, sizeof rm);
	memset(&p, 0, sizeof p);
	n->channels = 4;
	n->sample_rate = (int)RATE;
	n->ramp_step = 1.0f;
	for (int i = 0; i < 4; i++) {
		atomic_init(&n->chan_target[i], 1.0f);
		n->chan_cur[i] = 1.0f;
	}
	n->upstream_ring = &ring;
	_Atomic uint32_t quantum;
	atomic_init(&quantum, 0);
	n->upstream_quantum = &quantum;
	n->rate_match = &rm;
	n->position = &p;
	n->stream = (struct pw_stream *)&p;   /* only ever handed to the stubs */
	n->dropped_last = -1;
	p.clock.duration = FX_FLOATS;
	p.clock.rate = SPA_FRACTION(1, RATE);
	snprintf(p.clock.name, sizeof p.clock.name, "clock.system.monotonic");

	static float sink[4][FX_FLOATS * 2];
	float *dst[4] = { sink[0], sink[1], sink[2], sink[3] };
	double made = 0.0, taken = 0.0, lo = 1.0, hi = 1.0;
	uint32_t deepest = 0, dry = 0, cycles = SECONDS * RATE / FX_FLOATS;
	fx_rate = 1.0;
	/* It starts where the loop wants it: two quanta. */
	static const float zero[4 * REAC_SAMPLES_PER_PKT];
	while (reac_ring_readable(&ring) < 2 * FX_FLOATS)
		reac_ring_write(&ring, zero, REAC_SAMPLES_PER_PKT, 4);

	for (uint32_t i = 0; i < cycles; i++) {
		p.clock.nsec = 1000000000ull + (uint64_t)((double)i * FX_FLOATS * 1e9 / RATE);
		p.clock.position += FX_FLOATS;
		made += FX_FLOATS * fx_rate;
		uint32_t get = (uint32_t)made;
		made -= get;
		struct plane_spec g[4];
		for (int c = 0; c < 4; c++)
			g[c] = (struct plane_spec){ get, get * 4, get * 4, 0, 0 };
		fx_build(4, g, 0);
		on_process(n);
		for (int c = 0; c < 4; c++) {
			free(fx_sbuf.datas[c].data);
			free(fx_sbuf.datas[c].chunk);
		}
		free(fx_sbuf.datas);
		uint32_t depth = reac_ring_readable(&ring);
		if (depth > deepest)
			deepest = depth;
		if (fx_rate < lo) lo = fx_rate;
		if (fx_rate > hi) hi = fx_rate;
		taken += FX_FLOATS * (1.0 + wire_ppm * 1e-6) / REAC_SAMPLES_PER_PKT;
		for (; taken >= 1.0; taken -= 1.0)
			if (reac_ring_read_planar(&ring, dst, 4, REAC_SAMPLES_PER_PKT)
			    < REAC_SAMPLES_PER_PKT)
				dry++;
	}
	uint32_t dropped = reac_sink_node_dropped_frames(n);
	printf("wire %+.0f ppm, %u s: ratio %.6f..%.6f, last %.6f; ring at most %u of %u samples, "
	       "%u at the end; %u samples dropped, %u slots without audio\n", wire_ppm, SECONDS,
	       lo, hi, fx_rate, deepest, ring.capacity, reac_ring_readable(&ring), dropped, dry);
	int bad = 0;
	if (fx_rate_calls == 0) {
		fprintf(stderr, "FAIL: the loop never ran\n");
		bad = 1;
	}
	if (dropped || dry) {
		fprintf(stderr, "FAIL: audio was lost\n");
		bad = 1;
	}
	if (deepest > 4 * FX_FLOATS) {
		fprintf(stderr, "FAIL: the ring is meant to stay near two quanta (%u samples)\n",
		        2 * FX_FLOATS);
		bad = 1;
	}
	/* And the slave is told how much one cycle brings. */
	uint32_t q = atomic_load(&quantum);
	if (q + 1 < FX_FLOATS || q > FX_FLOATS + 1) {
		fprintf(stderr, "FAIL: the slave is told a quantum of %u, it is %u\n", q, FX_FLOATS);
		bad = 1;
	}
	/* The ratio is the wire's rate, to 20 ppm. */
	if (fabs(fx_rate - 1.0 - wire_ppm * 1e-6) > 20e-6) {
		fprintf(stderr, "FAIL: the resampler is told %.1f ppm for a wire at %.1f ppm\n",
		        (fx_rate - 1.0) * 1e6, wire_ppm);
		bad = 1;
	}
	return bad;
}
