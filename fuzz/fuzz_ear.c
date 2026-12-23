// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* libFuzzer harness: THE PORT EAR (src/reac_port_ear.c), the socket a guarded port
 * listens on for a master on any VLAN. Every frame the kernel hands it goes through
 * feed_classified(): libreac names its VLAN, the ear strips the tags in place, and the
 * frame is offered to that VLAN's hunt.
 *
 * This harness links libreac (fuzz/build-wire.sh), which the harnesses of fuzz/build.sh
 * do not: the ear's own code is the tag strip and the table of hunts, and both are
 * driven by what libreac answers for the bytes of the frame.
 *
 * Input: records until the input ends, each
 *   [0]    flags: bit 0 the kernel reported a VLAN tag in the auxiliary data;
 *                 bit 1 the frame is screened against our own addresses
 *   [1..2] that tag's TCI
 *   [3..4] milliseconds since the record before
 *   [5..6] the frame's length, capped at what a receive hands the ear
 *   [..]   the frame
 *
 * Each frame is handed over in a buffer of exactly its length, so a read or a write one
 * byte past it is AddressSanitizer's.
 *
 * Properties, each an abort():
 *   - the table never holds more VLANs than it has room for, and never one twice;
 *   - a frame is counted at most once;
 *   - the masters it reports are within the room it was given. */
#include "../src/reac_port_ear.c"

#include "fuzz.h"

#define EAR_FRAME_MAX 2048   /* the receive buffer of reac_port_ear_drain */

static void check_table(const struct reac_port_ear *e)
{
	if (e->n < 0 || e->n > REAC_PORT_EAR_VIDS)
		abort();
	for (int i = 0; i < e->n; i++) {
		if (!e->v[i].hunt)
			abort();
		for (int j = i + 1; j < e->n; j++)
			if (e->v[i].vid == e->v[j].vid)
				abort();
	}
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	if (size > FUZZ_INPUT_MAX)
		return 0;
	struct fuzz_in in = fuzz_in(data, size);
	static const uint8_t mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
	struct reac_own_macs own = { .n = 1 };
	memcpy(own.mac[0], mac, 6);

	struct reac_port_ear e;
	memset(&e, 0, sizeof e);
	e.fd = -1;
	memcpy(e.mac, mac, 6);
	uint64_t now = 1000000000ULL;

	while (in.n > 0) {
		const uint8_t flags = fuzz_u8(&in);
		const uint16_t tci = fuzz_u16(&in);
		now += (uint64_t)fuzz_u16(&in) * 1000000ULL;
		size_t n = fuzz_u16(&in);
		if (n > EAR_FRAME_MAX)
			n = EAR_FRAME_MAX;
		if (n > in.n)
			n = in.n;
		uint8_t *frame = malloc(n ? n : 1);
		if (!frame)
			abort();
		memcpy(frame, in.p, n);
		in.p += n;
		in.n -= n;

		const unsigned long before = e.frames;
		feed_classified(&e, frame, n, flags & 1, tci, (flags & 2) ? &own : NULL, now);
		free(frame);
		if (e.frames - before > 1)
			abort();
		check_table(&e);
	}

	struct reac_port_master out[4];
	int undecided = 0;
	const int got = reac_port_ear_masters(&e, now, out, 4, &undecided);
	if (got < 0 || got > 4)
		abort();
	(void)reac_port_ear_crowded(&e, now);
	reac_port_ear_close(&e);
	return 0;
}
