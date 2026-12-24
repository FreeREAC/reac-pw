// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* Our own stream is never a rival (#8), through libreac's hunt.
 *
 * A mirrored port hands the sniffer this host's master stream, sourced from a SECOND
 * interface (OWN2), not from the NIC it listens on (OURS). With reac_own_echo_screen in the
 * path, as sniffer_drain has it, the hunt never sees that stream; without it the hunt takes
 * us for a foreign desk and we give the wire up. The interface table itself is
 * test_reac_own_macs's, and the hunt's own decisions are tested in libreac. */
#include <reac/reac.h>
#include <reac/reac_arbitration.h>
#include <reac/reac_ctrlblk.h>
#include <reac/reac_encode.h>
#include "reac_libreac_sizes.h"   /* one step only: the calls pass the size of the buffer */
#include <reac/reac_hunt.h>
#include <reac/reac_master.h>

#include <stdio.h>
#include <string.h>
#include "reac_own_macs.h"
#include "reac_facts_pw.h"   /* the protocol's numbers, from their one declaration */

#define CHK(c) do { if (!(c)) { fprintf(stderr, "FAIL: %s (line %d)\n", #c, __LINE__); return 1; } } while (0)

#define SEC 1000000000ULL

static const uint8_t OURS[6]  = { 0x34, 0x5a, 0x60, 0x9f, 0x9e, 0xbe };  /* the NIC the sniffer is on */
static const uint8_t OWN2[6]  = { 0x34, 0x5a, 0x60, 0x9f, 0x9e, 0xc0 };  /* another NIC of this host */
static const uint8_t DESK[6]  = { 0x00, 0x40, 0xab, 0xc9, 0xcc, 0x03 };  /* a real M-200 */
static const uint8_t BCAST[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

/* Ten copies, 3 ms apart: libreac's hunt takes a rival only after some frames over some time. */
#define COPIES 10
#define GAP_NS (3ULL * 1000000ULL)

/* What one pass of a stream did at the screen. */
struct heard {
	int said;      /* the screen's own mark: it reports an address once */
	int firsts;    /* frames the screen called the first of our own */
	int dropped;   /* frames that never reached the hunt */
};

/* A desk's master stream from `src`, a head-amp record and the cfea announce, as the port
 * delivers it: each frame through the screen first, then to the hunt.
 * PRE:  `h` is initialised; `scr` NULL leaves the screen out; `src` is one of the three above.
 * POST: 0 when all 2 * COPIES frames were built and given on, with `*w` counting this pass
 *       alone; -1 when a frame could not be built. */
static int stream(struct reac_hunt *h, const struct reac_own_macs *scr, const uint8_t src[6],
                  uint64_t now, struct heard *w)
{
	static struct reac_master m;

	*w = (struct heard){ 0 };
	reac_master_init(&m, src, NULL, REAC_PKT_RATE_96K);
	for (int k = 0; k < COPIES; k++) {
		uint8_t rec[2048], ann[2048];
		float *none[1] = { NULL };
		size_t rn = reac_ctrl_build_headamp(rec, BCAST, src, 0x30, REACPW_S1608_HEADAMP_BASE,
		                                    REAC_HEADAMP_PARAM_PHANTOM, 1);
		int an = reac_downstream_build(ann, sizeof ann, none, 0, REAC_SAMPLES_PER_PKT, 7, src);

		if (rn == 0 || an <= 0 || reac_master_stamp(&m, ann, REAC_M_EMIT_ANNOUNCE, 0) != 0)
			return -1;
		const uint8_t *frame[2] = { rec, ann };
		const size_t len[2] = { rn, (size_t)an };
		for (int i = 0; i < 2; i++) {
			enum reac_own_echo e = scr ? reac_own_echo_screen(scr, &w->said, frame[i], len[i])
			                           : REAC_OWN_ECHO_NONE;

			w->firsts += e == REAC_OWN_ECHO_FIRST;
			if (e != REAC_OWN_ECHO_NONE)
				w->dropped++;
			else
				reac_hunt_observe(h, frame[i], len[i], now + (uint64_t)k * GAP_NS, NULL);
		}
	}
	return 0;
}

int main(void)
{
	struct reac_own_macs own = { .n = 2 };
	uint64_t t0 = 100 * SEC;
	struct reac_hunt h;
	struct heard w;

	memcpy(own.mac[0], OURS, 6);
	memcpy(own.mac[1], OWN2, 6);

	/* CONTROL: with the screen out of the path our own stream, sourced from the second
	 * interface, is a foreign desk. This is the defect. */
	reac_hunt_init(&h, OURS, t0);
	CHK(stream(&h, NULL, OWN2, t0, &w) == 0 && w.dropped == 0);
	reac_hunt_step(&h, t0 + SEC / 10);
	CHK(h.arb.state == REAC_SEGMENT_FOREIGN);
	CHK(h.arb.rival == REAC_RIVAL_DESK);
	CHK(h.verdict == REAC_HUNT_SLAVE);

	/* THE FIX: the same stream through the screen never reaches the hunt, and the window
	 * closes on a wire nobody else spoke on: we stay master. */
	reac_hunt_init(&h, OURS, t0);
	CHK(stream(&h, &own, OWN2, t0, &w) == 0);
	CHK(w.dropped == 2 * COPIES && w.firsts == 1 && w.said == 1);
	CHK(h.arb.state != REAC_SEGMENT_FOREIGN);
	CHK(h.arb.rival != REAC_RIVAL_DESK);
	CHK(reac_hunt_step(&h, t0 + REAC_HUNT_WINDOW_NS + SEC) >= 0);
	CHK(h.verdict != REAC_HUNT_SLAVE);
	CHK(reac_hunt_role(&h) == REAC_ROLE_MASTER);

	/* THE LISTENING NIC'S OWN ADDRESS is dropped too. */
	reac_hunt_init(&h, OURS, t0);
	CHK(stream(&h, &own, OURS, t0, &w) == 0);
	CHK(w.dropped == 2 * COPIES && w.firsts == 1);

	/* A REAL DESK STILL IS ONE: the screen drops our addresses and nothing else. */
	reac_hunt_init(&h, OURS, t0);
	CHK(stream(&h, &own, DESK, t0, &w) == 0);
	CHK(w.dropped == 0 && w.firsts == 0 && w.said == 0);
	reac_hunt_step(&h, t0 + SEC / 10);
	CHK(h.arb.rival == REAC_RIVAL_DESK);
	CHK(h.verdict == REAC_HUNT_SLAVE);
	CHK(memcmp(h.arb.mac, DESK, 6) == 0);

	printf("ok: our own stream from another interface is dropped before the hunt, which takes "
	       "it for a desk when it is not, and a real desk is still joined\n");
	return 0;
}
