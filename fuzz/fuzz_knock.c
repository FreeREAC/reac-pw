// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* libFuzzer harness: THE KNOCK (src/reac_knock_wire.c), the one place the daemon
 * transmits on a wire nobody has claimed, and the reader of what answers it.
 *
 * This harness links libreac (fuzz/build-wire.sh): the knock is libreac's licence and
 * libreac's master, stepped by this file's clock.
 *
 * Input: operations until the input ends, each
 *   [0]    the operation, mod 4: hear a frame, step, run, take the answer
 *   [1..2] milliseconds since the operation before
 *   hear:  [3] bit 0 the frame is evidence of a box or a master; [4..5] its length,
 *          capped at what a receive hands the daemon; then the frame
 *   step:  [3] bit 0 tagged REAC is on this parent's VLANs
 *
 * Properties, each an abort():
 *   - A FRAME LEAVES ONLY INSIDE A KNOCK: after the step that opened one, and before
 *     the frame that answered it or the trunk that ended it;
 *   - A KNOCK OPENS ONLY ON A SILENT WIRE: never sooner than REAC_KNOCK_LISTEN_NS
 *     after a frame was heard on it;
 *   - what leaves is one whole downstream frame;
 *   - the answers kept are within the table, each within a frame. */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "reac_knock_wire.h"

#include "fuzz.h"

#define KNOCK_FRAME_MAX 2048

struct model {
	int knocking;        /* a knock is open: a frame may leave */
	uint64_t heard_ns;   /* the last frame heard, 0 = none */
	uint64_t now;
};

static int on_send(void *ctx, const uint8_t *frame, size_t len)
{
	const struct model *m = ctx;
	if (!m->knocking)
		abort();
	if (!frame || len != REAC_FRAME_BYTES)
		abort();
	return 0;
}

static void check_answers(const struct reac_knock_wire *w)
{
	if (w->n_answer < 0 || w->n_answer > REAC_KNOCK_WIRE_ANSWERS)
		abort();
	for (int i = 0; i < w->n_answer; i++)
		if (w->answer_len[i] == 0 || w->answer_len[i] > REAC_FRAME_BYTES)
			abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	if (size > FUZZ_INPUT_MAX)
		return 0;
	struct fuzz_in in = fuzz_in(data, size);
	static const uint8_t src[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
	struct model m = { 0, 0, 1000000000ULL };
	struct reac_knock_wire w;
	reac_knock_wire_init(&w, src, 4000, m.now);

	while (in.n > 0) {
		const uint8_t op = fuzz_u8(&in) & 3;
		m.now += (uint64_t)fuzz_u16(&in) * 1000000ULL;
		switch (op) {
		case 0: {
			const int evidence = fuzz_u8(&in) & 1;
			size_t n = fuzz_u16(&in);
			if (n > KNOCK_FRAME_MAX)
				n = KNOCK_FRAME_MAX;
			if (n > in.n)
				n = in.n;
			uint8_t *frame = malloc(n ? n : 1);
			if (!frame)
				abort();
			memcpy(frame, in.p, n);
			in.p += n;
			in.n -= n;
			const enum reac_knock_wire_act act =
				reac_knock_wire_heard(&w, m.now, frame, n, evidence);
			free(frame);
			m.heard_ns = m.now;
			if (act == REAC_KNOCK_WIRE_ACT_HUSH)
				m.knocking = 0;
			break;
		}
		case 1: {
			const int trunk = fuzz_u8(&in) & 1;
			const enum reac_knock_wire_act act =
				reac_knock_wire_step(&w, NULL, m.now, trunk);
			if (act == REAC_KNOCK_WIRE_ACT_TRUNK)
				m.knocking = 0;
			if (act == REAC_KNOCK_WIRE_ACT_KNOCK) {
				if (m.heard_ns && m.now - m.heard_ns < REAC_KNOCK_LISTEN_NS)
					abort();
				m.knocking = 1;
			}
			break;
		}
		case 2:
			if (reac_knock_wire_run(&w, m.now, on_send, &m) < 0)
				abort();
			break;
		default:
			reac_knock_wire_answer_taken(&w);
			break;
		}
		check_answers(&w);
		if (m.knocking != (w.state == REAC_KNOCK_WIRE_KNOCKING))
			abort();
	}
	return 0;
}
