// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* libFuzzer harness: THE KNOCK (src/reac_knock_wire.c), the one place the daemon
 * transmits on a wire nobody has claimed, and the reader of what answers it.
 *
 * This harness links libreac (fuzz/build.sh): the knock is libreac's licence and
 * libreac's master, stepped by the clock of the input.
 *
 * Input: operations until the input ends or ten minutes of the wire have passed, each
 *   [0]    bits 0-1 the operation: hear a frame, step, run, take the answer;
 *          bit 2 the wire refuses what this run sends
 *   [1..2] milliseconds since the operation before
 *   hear:  [3] bit 0 the frame is evidence of a box or a master; [4..5] its length,
 *          capped at what a receive hands the daemon; then the frame
 *   step:  [3] bit 0 tagged REAC is on this parent's VLANs
 *
 * The expectations come from a model of the wire the harness keeps from the operations
 * alone, by the rules of src/reac_knock_wire.h: whether a knock is open, whether the wire
 * is a trunk's, since when it has been silent, and which frames answered.
 *
 * Properties, each an abort():
 *   - A FRAME LEAVES ONLY INSIDE A KNOCK: after the step that opened one, and before
 *     the frame that answered it or the trunk that ended it;
 *   - A KNOCK OPENS ONLY ON A SILENT WIRE: never sooner than REAC_KNOCK_LISTEN_NS
 *     after the wire came up, a frame was heard on it, or its tags stopped;
 *   - what leaves is one whole downstream frame of ours with a control block, never the
 *     filler of a stream;
 *   - a run says how many frames left;
 *   - each change is told once: the answer, the trunk, the end of the trunk;
 *   - the state it reads as is the one those changes give;
 *   - the answers kept are the control frames heard from the answer on, the first four. */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "reac_knock_wire.h"

#include "fuzz.h"

#define HEARD_MAX 2048   /* the receive buffer of the daemon's sniffer */
/* The wire's ten minutes: twenty of the longest rests between two knocks, which the backoff
 * reaches in one, and a bound on the slots one input steps the master through. */
#define WIRE_NS (600ULL * 1000000000ULL)

/* contract: libreac 1.12.3 include/reac/reac_knock.h:74-85 (half a second of silence) */
#define LISTEN_NS (500ULL * 1000000ULL)
/* contract: facts/reac_facts.h:186 (REAC_FRAME_BYTES), :33 (REAC_ETHERTYPE), :192-195 (the
 * end marker), :212, 240 (the type word at 16, the control block's end at 50) */
#define FRAME_BYTES 1492
#define TYPE_AT 16
#define BLOCK_END 50
/* contract: src/reac_knock_wire.h:83-85 (the control frames kept) */
#define KEPT_MAX 4

/* the NIC's own address */
static const uint8_t g_src[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };

struct model {
	uint64_t now;
	uint64_t quiet_ns;   /* since when the wire is silent: it came up, its last frame, its
	                      * tags stopped */
	int knocking;        /* a knock is open: a frame may leave */
	int trunk;           /* tagged REAC is on this parent's VLANs */
	int answered;        /* the knock was answered and the answer is not taken yet */
	int refuse;          /* the wire refuses what this run sends */
	int left;            /* frames of this run the wire took */
	int n_kept;          /* the answers */
	size_t kept_len[KEPT_MAX];
	uint8_t kept[KEPT_MAX][FRAME_BYTES];
};

static FUZZ_NOINLINE void check_inside(const struct model *m)
{
	/* A frame leaves only while a knock is open.
	 * contract: src/reac_knock_wire.h:87-92 (nothing sent while listening; a frame heard
	 * ends the knock), :44-46 (nothing is sent on a trunk), :171-172 (0 when not knocking)
	 * mutant: src/reac_knock_wire.c:239 `w->state != REAC_KNOCK_WIRE_KNOCKING || ` -> ``
	 * input: answered */
	if (!m->knocking)
		abort();
}

/* One whole downstream frame, to everybody, from our own address, with a control block:
 * its type word is not the filler's 00 00. */
static int is_control_frame(const uint8_t *f, size_t n)
{
	static const uint8_t all[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	return f && n == FRAME_BYTES && memcmp(f, all, 6) == 0 && memcmp(f + 6, g_src, 6) == 0 &&
	       f[12] == 0x88 && f[13] == 0x19 && (f[TYPE_AT] || f[TYPE_AT + 1]) &&
	       f[n - 2] == 0xc2 && f[n - 1] == 0xea;
}

static FUZZ_NOINLINE void check_frame(const uint8_t *frame, size_t len)
{
	/* What leaves is a whole downstream frame with a control block; the filler, which is the
	 * stream, never does.
	 * contract: src/reac_knock_wire.h:22-30 (libreac's own master without its filler, no
	 * stream knock), :110 (the NIC's own address); facts/reac_facts.h:186 (1492 bytes)
	 * mutant: src/reac_knock_wire.c:261 `emit == REAC_M_EMIT_FILLER` -> `0`
	 * input: knock
	 * mutant: src/reac_knock_wire.c:271 `counter, w->src` -> `counter, w->answer_src`
	 * input: knock
	 * mutant: src/reac_knock_wire.c:273 `sizeof frame` -> `sizeof frame - 2`
	 * input: knock */
	if (!is_control_frame(frame, len))
		abort();
}

static FUZZ_NOINLINE void check_silence(const struct model *m)
{
	/* A knock opens only on a wire that carried no frame for half a second, counted from
	 * the last one heard, from the link coming up, or from the end of a trunk's tags.
	 * contract: src/reac_knock_wire.h:88-89, 140-141 (nothing is sent until the licence is
	 * granted), :100 (listening again from now), :157 (any frame cancels it); libreac 1.12.3
	 * include/reac/reac_knock.h:74-85 (REAC_KNOCK_LISTEN_NS)
	 * mutant: src/reac_knock_wire.c:203 `reac_knock_heard(&w->licence, now_ns);` -> ``
	 * input: heard-first
	 * mutant: src/reac_knock_wire.c:27 `now_ns` -> `0`
	 * input: early-step
	 * mutant: src/reac_knock_wire.c:157 `reac_knock_init(&w->licence, now_ns);` -> ``
	 * input: trunk-first */
	if (m->now - m->quiet_ns < LISTEN_NS)
		abort();
}

static FUZZ_NOINLINE void check_act(enum reac_knock_wire_act act, enum reac_knock_wire_act want)
{
	/* Each change is told once: the evidence that answers a knock, tagged REAC appearing on
	 * the parent's VLANs and stopping. A frame that is no evidence ends nothing, and a knock
	 * that is open does not open again.
	 * contract: src/reac_knock_wire.h:94-101 (returned once per change), :158-161 (evidence
	 * is the answer, unknown-role filler is not), :165-166 (on a trunk nothing changes)
	 * mutant: src/reac_knock_wire.c:205 `&& evidence` -> ``
	 * input: filler-flood
	 * mutant: src/reac_knock_wire.c:148 `REAC_KNOCK_WIRE_ACT_NONE` -> `REAC_KNOCK_WIRE_ACT_TRUNK`
	 * input: trunk-first
	 * mutant: src/reac_knock_wire.c:164 `REAC_KNOCK_WIRE_ACT_NONE` -> `REAC_KNOCK_WIRE_ACT_KNOCK`
	 * input: knock */
	if (act != want)
		abort();
}

static FUZZ_NOINLINE void check_left(int said, const struct model *m)
{
	/* A run returns how many frames left: those the wire took, not those it refused.
	 * contract: src/reac_knock_wire.h:171-172 (returns how many were sent), :103 (0 when the
	 * frame left, -1 when it did not)
	 * mutant: src/reac_knock_wire.c:282 `sent++;` -> ``
	 * input: knock
	 * mutant: src/reac_knock_wire.c:276 `w->send_errors++;` -> `left = 1;`
	 * input: wire-refuses */
	if (said != m->left)
		abort();
}

static FUZZ_NOINLINE void check_state(const struct reac_knock_wire *w, const struct model *m)
{
	/* The wire reads as knocking while a knock is open, as a trunk's while its tags are
	 * heard, as answered from the answer until it is taken, and as listening otherwise.
	 * contract: src/reac_knock_wire.h:87-92 (the four states), :177 (the answer handed on)
	 * mutant: src/reac_knock_wire.c:206 `w->state = REAC_KNOCK_WIRE_ANSWERED;` -> ``
	 * input: answered
	 * mutant: src/reac_knock_wire.c:149 `w->state = REAC_KNOCK_WIRE_TRUNK;` -> ``
	 * input: trunk
	 * mutant: src/reac_knock_wire.c:233 `REAC_KNOCK_WIRE_LISTENING` -> `REAC_KNOCK_WIRE_KNOCKING`
	 * input: answered */
	if (w->state != (m->trunk      ? REAC_KNOCK_WIRE_TRUNK
	                 : m->knocking ? REAC_KNOCK_WIRE_KNOCKING
	                 : m->answered ? REAC_KNOCK_WIRE_ANSWERED
	                               : REAC_KNOCK_WIRE_LISTENING))
		abort();
}

static int answers_are(const struct reac_knock_wire *w, const struct model *m)
{
	if (w->n_answer != m->n_kept)
		return 0;
	for (int i = 0; i < m->n_kept; i++)
		if (w->answer_len[i] != m->kept_len[i] ||
		    memcmp(w->answer[i], m->kept[i], m->kept_len[i]) != 0)
			return 0;
	return 1;
}

static FUZZ_NOINLINE void check_answers(const struct reac_knock_wire *w, const struct model *m)
{
	/* The answers kept are the control frames heard from the answer on, in order, the first
	 * four, each cut to a frame's length; filler is not kept, and an answer that was taken
	 * is forgotten.
	 * contract: src/reac_knock_wire.h:83-85, 164-165 (what is kept), :177 (forget it)
	 * mutant: src/reac_knock_wire.c:220 `> REAC_CTRL_FILLER` -> `>= REAC_CTRL_FILLER`
	 * input: answer-in-filler
	 * mutant: src/reac_knock_wire.c:222 `w->answer[w->n_answer]` -> `w->answer[0]`
	 * input: five-answers
	 * mutant: src/reac_knock_wire.c:221 `len < REAC_FRAME_BYTES ? len : REAC_FRAME_BYTES` -> `len`
	 * input: long-answer
	 * mutant: src/reac_knock_wire.c:231 `w->n_answer = 0;` -> ``
	 * input: answered */
	if (!answers_are(w, m))
		abort();
}

static int on_send(void *ctx, const uint8_t *frame, size_t len)
{
	struct model *m = ctx;
	check_inside(m);
	check_frame(frame, len);
	if (m->refuse)
		return -1;
	m->left++;
	return 0;
}

/* A REAC frame whose type word is not the filler's 00 00.
 * contract: libreac 1.12.3 include/reac/reac_ctrlblk.h:302-304 */
static int is_control(const uint8_t *f, size_t n)
{
	return n >= BLOCK_END && f[12] == 0x88 && f[13] == 0x19 && (f[TYPE_AT] || f[TYPE_AT + 1]);
}

static void hear(struct reac_knock_wire *w, struct model *m, struct fuzz_in *in)
{
	const int evidence = fuzz_u8(in) & 1;
	const uint8_t *p;
	size_t n = fuzz_u16(in);
	n = fuzz_take(in, n < HEARD_MAX ? n : HEARD_MAX, &p);
	uint8_t *frame = fuzz_dup(p, n);
	const enum reac_knock_wire_act act = reac_knock_wire_heard(w, m->now, frame, n, evidence);

	enum reac_knock_wire_act want = REAC_KNOCK_WIRE_ACT_NONE;
	if (!m->trunk) {
		m->quiet_ns = m->now;
		if (m->knocking && evidence) {
			m->knocking = 0;
			m->answered = 1;
			m->n_kept = 0;
			want = REAC_KNOCK_WIRE_ACT_HUSH;
		}
		if (m->answered && m->n_kept < KEPT_MAX && is_control(frame, n)) {
			const size_t len = n < FRAME_BYTES ? n : FRAME_BYTES;
			memcpy(m->kept[m->n_kept], frame, len);
			m->kept_len[m->n_kept++] = len;
		}
	}
	free(frame);
	check_act(act, want);
}

static void step(struct reac_knock_wire *w, struct model *m, int trunk)
{
	const enum reac_knock_wire_act act = reac_knock_wire_step(w, NULL, m->now, trunk);

	enum reac_knock_wire_act want = REAC_KNOCK_WIRE_ACT_NONE;
	if (trunk && !m->trunk) {
		m->trunk = 1;
		m->knocking = m->answered = 0;
		want = REAC_KNOCK_WIRE_ACT_TRUNK;
	} else if (!trunk && m->trunk) {
		m->trunk = 0;
		m->quiet_ns = m->now;
		want = REAC_KNOCK_WIRE_ACT_UNTRUNK;
	} else if (!trunk && !m->knocking && act == REAC_KNOCK_WIRE_ACT_KNOCK) {
		/* a knock may open here; whether the wire was silent long enough is the next check */
		check_silence(m);
		m->knocking = 1;
		m->answered = 0;
		m->n_kept = 0;
		want = REAC_KNOCK_WIRE_ACT_KNOCK;
	}
	check_act(act, want);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	if (size >= FUZZ_INPUT_MAX)
		return 0;
	struct fuzz_in in = fuzz_in(data, size);
	struct model m;
	memset(&m, 0, sizeof m);
	m.now = m.quiet_ns = 1000000000ULL;
	struct reac_knock_wire w;
	reac_knock_wire_init(&w, g_src, 4000, m.now);

	while (in.n > 0 && m.now < WIRE_NS) {
		const uint8_t op = fuzz_u8(&in);
		m.now += (uint64_t)fuzz_u16(&in) * 1000000ULL;
		switch (op & 3) {
		case 0:
			hear(&w, &m, &in);
			break;
		case 1:
			step(&w, &m, fuzz_u8(&in) & 1);
			break;
		case 2:
			m.refuse = op & 4;
			m.left = 0;
			check_left(reac_knock_wire_run(&w, m.now, on_send, &m), &m);
			break;
		default:
			reac_knock_wire_answer_taken(&w);
			m.answered = 0;
			m.n_kept = 0;
			break;
		}
		check_state(&w, &m);
		check_answers(&w, &m);
	}
	return 0;
}
