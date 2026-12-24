// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* libFuzzer harness: THE PORT EAR (src/reac_port_ear.c), the socket a guarded port
 * listens on for a master on any VLAN. Every frame the kernel hands it goes through
 * feed_classified(): libreac names its VLAN, the ear takes the tags out of it in place,
 * and the frame is offered to that VLAN's hunt.
 *
 * This harness links libreac (fuzz/build.sh): the ear's own code is the tag strip, the
 * table of hunts and the report of what they found, and all three are driven by what
 * libreac answers for the bytes of a frame. It includes the reader's source, to reach the
 * step behind the socket: that step takes a buffer of exactly the frame's length, so a
 * read or a write one byte past the frame is AddressSanitizer's, where the socket's own
 * loop reads into a buffer of 2048.
 *
 * Input: records until the input ends, each
 *   [0]    flags: bit 0 the kernel reported a VLAN tag in the auxiliary data;
 *                 bit 1 the frame is screened against our own addresses;
 *                 bit 2 the port forgets everything it heard, before the frame
 *   [1..2] that tag's TCI
 *   [3..4] milliseconds since the record before
 *   [5..6] the frame's length, capped at what a receive hands the ear
 *   [..]   the frame
 *
 * The expectations come from the bytes of the frame, read here by the tag grammar
 * libreac documents (<reac/transport/reac_topo.h>:105-119), and from a table of VLANs the
 * harness keeps by the rules of src/reac_port_ear.h.
 *
 * Properties, each an abort():
 *   - the ear counts every REAC frame, tagged or not, once, and nothing else;
 *   - its table holds the VLANs it heard, each once with a hunt, never more than it has
 *     room for, and only a VLAN gone stale gives its place up;
 *   - a frame is offered to the hunt of its own VLAN, unless it is ours or its VLAN has no
 *     room;
 *   - what the hunt is offered is the frame with its tags taken out and nothing else
 *     changed;
 *   - the port reads as crowded while a VLAN with no room was heard inside the window;
 *   - the masters it reports fit the room it is given, and each was heard on the VLAN it is
 *     reported on. */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <reac/reac_hunt.h>

#include "fuzz.h"

/* THE EAR'S DOOR TO A HUNT IS THE HARNESS'S: the reader is compiled into this file with its
 * call of reac_hunt_observe renamed, so the harness sees what each hunt is offered and
 * hands it on to libreac's. */
static int fuzz_hunt_observe(struct reac_hunt *h, const uint8_t *frame, size_t len,
                             uint64_t now_ns, struct reac_disco_sighting *out);
#define reac_hunt_observe fuzz_hunt_observe
#include "reac_port_ear.c"
#undef reac_hunt_observe

#define EAR_FRAME_MAX 2048   /* the receive buffer of reac_port_ear_drain */
#define EAR_MASTERS 4        /* the room the harness gives the report of masters */

/* contract: src/reac_port_ear.h:25-26 (untagged and 32 VLANs) */
#define EAR_VLANS 33
/* contract: libreac 1.12.3 include/reac/reac_disco.h:67-70 (a peer unheard for 5 s is gone) */
#define EAR_STALE_NS (5ULL * 1000000000ULL)
/* contract: src/reac_port_guard.h:22-23, libreac 1.12.3 include/reac/reac_hunt.h:84, 101-102
 * (three desk announces, one a second) */
#define EAR_WINDOW_NS (3ULL * 1000000000ULL)
/* contract: IEEE 802.3 (the type after the two addresses), 802.1Q (C-tag 0x8100, S-tag
 * 0x88a8: four bytes each, the VLAN in the low 12 bits of the last two) */
#define TYPE_AT 12
#define TAG_BYTES 4
#define TYPE_CTAG 0x8100
#define TYPE_STAG 0x88a8
/* contract: facts/reac_facts.h:33 (REAC_ETHERTYPE) */
#define TYPE_REAC 0x8819

#define FLAG_TCI 1
#define FLAG_SCREEN 2
#define FLAG_FORGET 4

/* the port's own address */
static const uint8_t g_mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };

struct record {
	uint8_t flags;
	uint16_t tci;
	uint16_t ms;
	const uint8_t *frame;
	size_t n;
};

static void next_record(struct fuzz_in *in, struct record *r)
{
	r->flags = fuzz_u8(in);
	r->tci = fuzz_u16(in);
	r->ms = fuzz_u16(in);
	size_t n = fuzz_u16(in);
	r->n = fuzz_take(in, n < EAR_FRAME_MAX ? n : EAR_FRAME_MAX, &r->frame);
}

/* What the bytes of one frame say. */
struct reading {
	int reac;       /* a REAC frame, tagged or not */
	int ours;       /* sent by the port itself, and the record asks for the screen */
	uint16_t vid;   /* its VLAN, 0 = none */
	size_t tags;    /* the tags still in its bytes */
};

/* The kernel's tag names the VLAN; with none, or a priority tag (VLAN 0), the first tag in
 * the bytes that names one does. Two tags at most, then the type.
 * contract: libreac 1.12.3 include/reac/transport/reac_topo.h:105-119 */
static struct reading read_frame(const struct record *r)
{
	struct reading x = { 0, 0, 0, 0 };
	const uint8_t *f = r->frame;
	size_t at = TYPE_AT;
	if (r->n < TYPE_AT + 2)
		return x;
	if (r->flags & FLAG_TCI)
		x.vid = r->tci & 0xfff;
	unsigned type = (unsigned)f[at] << 8 | f[at + 1];
	while (x.tags < 2 && (type == TYPE_CTAG || type == TYPE_STAG)) {
		if (r->n < at + TAG_BYTES + 2)
			return x;
		if (!x.vid)
			x.vid = (uint16_t)((f[at + 2] & 0x0f) << 8 | f[at + 3]);
		at += TAG_BYTES;
		x.tags++;
		type = (unsigned)f[at] << 8 | f[at + 1];
	}
	x.reac = type == TYPE_REAC;
	x.ours = (r->flags & FLAG_SCREEN) && memcmp(f + 6, g_mac, 6) == 0;
	return x;
}

/* What the ear offered a hunt while it took one frame. */
static struct {
	int calls;
	const struct reac_hunt *hunt;
	uint8_t *frame;
	size_t n;
} g_offer;

static void offer_clear(void)
{
	free(g_offer.frame);
	memset(&g_offer, 0, sizeof g_offer);
}

static int fuzz_hunt_observe(struct reac_hunt *h, const uint8_t *frame, size_t len,
                             uint64_t now_ns, struct reac_disco_sighting *out)
{
	free(g_offer.frame);
	g_offer.calls++;
	g_offer.hunt = h;
	g_offer.frame = fuzz_dup(frame, len);
	g_offer.n = len;
	return reac_hunt_observe(h, frame, len, now_ns, out);
}

/* The table the ear should hold. */
struct model {
	int n;
	struct {
		uint16_t vid;
		uint64_t last_ns;
	} v[EAR_VLANS];
	unsigned long frames;
	uint64_t crowded_ns;   /* when a VLAN with no room was last heard, 0 = never */
};

static void model_forget(struct model *m)
{
	m->n = 0;
	m->crowded_ns = 0;
}

/* The ear's place for a VLAN, -1 for none. */
static int place_of(const struct reac_port_ear *e, uint16_t vid)
{
	for (int i = 0; i < e->n && i < EAR_VLANS; i++)
		if (e->v[i].vid == vid)
			return i;
	return -1;
}

/* A frame of VLAN `vid` was heard: 1 when a hunt is to read it, 0 when there is no room.
 * A known VLAN keeps its place and a new one takes a free place. On a full table a VLAN
 * unheard for more than EAR_STALE_NS gives its place up; which of several does is the
 * ear's to choose, so the one it no longer holds is the one that did. */
static int model_hear(struct model *m, const struct reac_port_ear *e, uint16_t vid, uint64_t now)
{
	int at = -1, stale = 0;
	for (int i = 0; i < m->n && at < 0; i++)
		if (m->v[i].vid == vid)
			at = i;
	if (at < 0 && m->n < EAR_VLANS)
		at = m->n++;
	for (int i = 0; i < m->n && at < 0; i++)
		if (now - m->v[i].last_ns > EAR_STALE_NS) {
			stale = 1;
			if (place_of(e, m->v[i].vid) < 0)
				at = i;
		}
	if (at < 0) {
		if (!stale)
			m->crowded_ns = now;
		return stale;
	}
	m->v[at].vid = vid;
	m->v[at].last_ns = now;
	return 1;
}

/* Is the ear's table the model's: as many places, each with a hunt, and each VLAN of the
 * model in one of them? As many places as VLANs, so none is there twice. */
static int table_is(const struct reac_port_ear *e, const struct model *m)
{
	if (e->n != m->n)
		return 0;
	for (int i = 0; i < m->n; i++)
		if (!e->v[i].hunt || place_of(e, m->v[i].vid) < 0)
			return 0;
	return 1;
}

/* Was a REAC frame of `mac` heard on VLAN `vid` since the port last forgot? The input is
 * read again from its start. */
static int was_heard(struct fuzz_in in, uint16_t vid, const uint8_t mac[6])
{
	int heard = 0;
	while (in.n > 0) {
		struct record r;
		next_record(&in, &r);
		if (r.flags & FLAG_FORGET)
			heard = 0;
		const struct reading x = read_frame(&r);
		if (x.reac && !x.ours && x.vid == vid && memcmp(r.frame + 6, mac, 6) == 0)
			heard = 1;
	}
	return heard;
}

static int masters_heard(struct fuzz_in in, const struct reac_port_master *out, int n)
{
	for (int i = 0; i < n; i++)
		if (!was_heard(in, out[i].vid, out[i].mac))
			return 0;
	return 1;
}

static FUZZ_NOINLINE void check_count(const struct reac_port_ear *e, const struct model *m)
{
	/* Every REAC frame is counted once, tagged or not, our own echo too; a frame that is not
	 * REAC, or that ends inside its tags, is not.
	 * contract: src/reac_port_ear.h:6-8 (every VLAN is heard), libreac 1.12.3
	 * include/reac/transport/reac_topo.h:105-119 (what is a REAC frame)
	 * mutant: src/reac_port_ear.c:147 `kind != REAC_TOPO_TAGGED && ` -> ``
	 * input: tagged
	 * mutant: src/reac_port_ear.c:130 `e->frames++;` -> ``
	 * input: own-echo */
	if (e->frames != m->frames)
		abort();
}

static FUZZ_NOINLINE void check_table(const struct reac_port_ear *e, const struct model *m)
{
	/* The table holds the VLANs heard since the port last forgot, each in one place with a
	 * hunt of its own, and never more than 33; a full table lets a VLAN go only when it was
	 * not heard for 5 s.
	 * contract: src/reac_port_ear.h:25-26 (untagged and 32 VLANs), :63 (forget everything
	 * heard); libreac 1.12.3 include/reac/reac_disco.h:67-70 (the staleness bar)
	 * mutant: src/reac_port_ear.c:101 `e->v[i].vid == vid` -> `0`
	 * input: two-vlans
	 * mutant: src/reac_port_ear.c:105 `e->n < REAC_PORT_EAR_VIDS` -> `e->n < REAC_PORT_EAR_VIDS - 1`
	 * input: many-vlans
	 * mutant: src/reac_port_ear.c:114 `now - e->v[i].last_ns > REAC_DISCO_STALE_NS` -> `1`
	 * input: many-vlans
	 * mutant: src/reac_port_ear.c:85 `e->n = 0;` -> ``
	 * input: forget */
	if (!table_is(e, m))
		abort();
}

static FUZZ_NOINLINE void check_hunt(const struct reac_port_ear *e, int offered, uint16_t vid)
{
	/* A frame is offered once, to the hunt of its own VLAN; one we sent ourselves, or whose
	 * VLAN has no room, is offered to none.
	 * contract: src/reac_port_ear.h:9-10 (one hunt per VLAN), :59-60 (a VLAN with no room
	 * goes unheard); src/reac_own_macs.h:9-11 (our own frames never reach the hunt)
	 * mutant: src/reac_port_ear.c:103 `e->v[i].hunt` -> `e->v[0].hunt`
	 * input: two-vlans
	 * mutant: src/reac_port_ear.c:132 `!= REAC_OWN_ECHO_NONE` -> `== REAC_OWN_ECHO_FIRST`
	 * input: own-echo
	 * mutant: src/reac_own_macs.c:72 `frame + ETH_SRC_OFF` -> `frame`
	 * input: own-echo */
	if (g_offer.calls != offered || (offered && g_offer.hunt != e->v[place_of(e, vid)].hunt))
		abort();
}

static FUZZ_NOINLINE void check_strip(const uint8_t *want, size_t n)
{
	/* What the hunt reads is the frame without the tags the driver left in its bytes: the
	 * two addresses, then the REAC type and everything behind it, no byte more or less.
	 * contract: src/reac_port_ear.h:49-50 (one frame as the wire carried it, its tag read
	 * off), 802.1Q (a tag is four bytes)
	 * mutant: src/reac_port_ear.c:151 `n -= 4;` -> `n -= 2;`
	 * input: tagged
	 * mutant: src/reac_port_ear.c:150 `n - at - 4` -> `n - at - 5`
	 * input: double-tagged
	 * mutant: src/reac_port_ear.c:149 `while (` -> `if (`
	 * input: double-tagged */
	if (g_offer.n != n || memcmp(g_offer.frame, want, n) != 0)
		abort();
}

static FUZZ_NOINLINE void check_crowded(int crowded, const struct model *m, uint64_t now)
{
	/* The port is crowded from a frame of a VLAN there was no room for until three desk
	 * announces have passed without another, and never once it has forgotten.
	 * contract: src/reac_port_ear.h:39, 59-60 (a VLAN with no room to listen to), :63;
	 * src/reac_port_guard.h:22-23 (the window)
	 * mutant: src/reac_port_ear.c:117 `e->crowded_ns = now;` -> ``
	 * input: many-vlans
	 * mutant: src/reac_port_ear.c:211 `<= REAC_PORT_WINDOW_NS` -> `< REAC_PORT_WINDOW_NS`
	 * input: many-vlans
	 * mutant: src/reac_port_ear.c:86 `e->crowded_ns = 0;` -> ``
	 * input: forget */
	if (crowded != (m->crowded_ns != 0 && now - m->crowded_ns <= EAR_WINDOW_NS))
		abort();
}

static FUZZ_NOINLINE void check_room(int got, const struct reac_port_master *guard)
{
	/* No more masters than there is room for are reported, and none is written past the
	 * room: the entry after the last is the harness's own, as the harness left it.
	 * contract: src/reac_port_ear.h:54-57 (at most `max`)
	 * mutant: src/reac_port_ear.c:200 `got < max` -> `got <= max`
	 * input: five-masters */
	if (got < 0 || got > EAR_MASTERS || guard->vid != 0xa5a5)
		abort();
}

static FUZZ_NOINLINE void check_masters(struct fuzz_in in, const struct reac_port_master *out,
                                        int got)
{
	/* A master is reported with its own address, on the VLAN its frames were heard on, and
	 * not once the port has forgotten them. Which peer is a master is libreac's answer, and
	 * its harnesses' to prove.
	 * contract: src/reac_port_ear.h:54 (every master on the port now), src/reac_port_guard.h:37-42
	 * mutant: src/reac_port_ear.c:202 `e->v[i].vid` -> `e->v[0].vid`
	 * input: five-masters
	 * mutant: src/reac_port_ear.c:201 `h->arb.mac` -> `h->our_mac`
	 * input: five-masters */
	if (!masters_heard(in, out, got))
		abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	if (size >= FUZZ_INPUT_MAX)
		return 0;
	struct fuzz_in in = fuzz_in(data, size);
	struct reac_own_macs own = { .n = 1 };
	memcpy(own.mac[0], g_mac, 6);

	struct reac_port_ear e;
	memset(&e, 0, sizeof e);
	e.fd = -1;
	memcpy(e.mac, g_mac, 6);
	struct model m;
	memset(&m, 0, sizeof m);
	uint64_t now = 1000000000ULL;

	while (in.n > 0) {
		struct record r;
		next_record(&in, &r);
		now += (uint64_t)r.ms * 1000000ULL;
		if (r.flags & FLAG_FORGET) {
			reac_port_ear_forget(&e);
			model_forget(&m);
			check_table(&e, &m);
		}
		const struct reading x = read_frame(&r);
		uint8_t *frame = fuzz_dup(r.frame, r.n);
		feed_classified(&e, frame, r.n, r.flags & FLAG_TCI, r.tci,
		                (r.flags & FLAG_SCREEN) ? &own : NULL, now);
		free(frame);

		m.frames += x.reac;
		const int offered = x.reac && !x.ours && model_hear(&m, &e, x.vid, now);
		check_count(&e, &m);
		check_table(&e, &m);
		check_hunt(&e, offered, x.vid);
		if (offered) {
			const size_t cut = x.tags * TAG_BYTES;
			uint8_t *want = fuzz_dup(r.frame, r.n);
			memmove(want + TYPE_AT, want + TYPE_AT + cut, r.n - TYPE_AT - cut);
			check_strip(want, r.n - cut);
			free(want);
		}
		check_crowded(reac_port_ear_crowded(&e, now), &m, now);
		offer_clear();
	}

	/* the room for the report, and one guard entry after it */
	struct reac_port_master out[EAR_MASTERS + 1];
	memset(out, 0xa5, sizeof out);
	int undecided = 0;
	const int got = reac_port_ear_masters(&e, now, out, EAR_MASTERS, &undecided);
	check_room(got, &out[EAR_MASTERS]);
	check_masters(fuzz_in(data, size), out, got);
	reac_port_ear_close(&e);
	return 0;
}
