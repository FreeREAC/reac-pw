// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* The port's ear, fed libreac's own frames: a desk and a box on M are masters on the VLAN they
 * are on, a desk that enrols a box still is, a cold box's flood and our own echo are not, one
 * forged frame is not. */
#include "reac_port_ear.h"
#include "reac_facts_pw.h"
#include <reac/reac.h>
#include <reac/reac_ctrlblk.h>
#include <reac/reac_encode.h>
#include "reac_libreac_sizes.h"   /* one step only: the calls pass the size of the buffer */
#include <reac/reac_master.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

#define MS 1000000ull
static const uint8_t OURS[6]  = { 0x34, 0x5a, 0x60, 0x9f, 0x9e, 0xbe };
static const uint8_t DESK[6]  = { 0x00, 0x40, 0xab, 0xc9, 0xcc, 0x03 };
static const uint8_t BOX[6]   = { 0x00, 0x40, 0xab, 0xc4, 0x80, 0x41 };
static const uint8_t BCAST[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static struct reac_own_macs own;

/* The size of every buffer here, which is what libreac asks for. REAC_FRAME_BYTES would tie the test to
 * the real protocol: the copy finder changes that number here and not in libreac. It makes up frames far
 * longer than a real one, and each has to fit. */
#define ROOM 8192

static size_t desk(uint8_t f[ROOM], const uint8_t src[6], int announce)
{
	static struct reac_master m;
	float *none[1] = { NULL };
	reac_master_init(&m, src, NULL, REAC_PKT_RATE_96K);
	const size_t n = (size_t)reac_downstream_build(f, ROOM, none, 0, REAC_SAMPLES_PER_PKT, 7, src);
	if (announce)
		reac_master_stamp(&m, f, REAC_M_EMIT_ANNOUNCE, 0);
	return n;
}

static void desk_streams(struct reac_port_ear *e, uint16_t vid, const uint8_t src[6], uint64_t at)
{
	uint8_t f[ROOM];
	/* One announce, then sampled filler: 125 a second is what one in 64 leaves. */
	for (int k = 0; k < 12; k++)
		reac_port_ear_feed(e, vid, f, desk(f, src, k == 0), &own, at + (uint64_t)k * 8 * MS);
}

int main(void)
{
	struct reac_port_ear e;
	struct reac_port_master m[4];
	uint8_t f[ROOM];
	int un;
	own.n = 1;
	memcpy(own.mac[0], OURS, 6);

	memset(&e, 0, sizeof e); e.fd = -1; memcpy(e.mac, OURS, 6);
	desk_streams(&e, 0, DESK, 1000 * MS);
	CHECK(reac_port_ear_masters(&e, 1100 * MS, m, 4, &un) == 1 && m[0].vid == 0 &&
	      !memcmp(m[0].mac, DESK, 6) && m[0].kind == REAC_RIVAL_DESK, "an untagged desk is not heard");
	desk_streams(&e, 14, BOX, 1200 * MS);
	int n = reac_port_ear_masters(&e, 1300 * MS, m, 4, &un);
	CHECK(n == 2 && m[1].vid == 14, "a second master on VLAN 14 is not heard (%d)", n);
	CHECK(reac_port_ear_masters(&e, 9000 * MS, m, 4, &un) == 0, "a master that left is still there");
	reac_port_ear_close(&e);

	/* ONE FORGED ANNOUNCE is not a master, and while it is fresh nothing is decided. */
	e.fd = -1;
	reac_port_ear_feed(&e, 0, f, desk(f, DESK, 1), &own, 1000 * MS);
	CHECK(reac_port_ear_masters(&e, 1010 * MS, m, 4, &un) == 0 && un, "one frame decided a port");
	CHECK(reac_port_ear_masters(&e, 1500 * MS, m, 4, &un) == 0, "one frame became a master");
	reac_port_ear_close(&e);

	/* OUR OWN STREAM, mirrored back. */
	e.fd = -1;
	desk_streams(&e, 0, OURS, 1000 * MS);
	CHECK(reac_port_ear_masters(&e, 1100 * MS, m, 4, &un) == 0 && !un && e.n == 0, "we heard ourselves");

	/* A BOX THAT LOST ITS MASTER floods filler: it is waiting for one. */
	for (int k = 0; k < 500; k++) {
		const size_t fn = reac_ctrl_build_flood_filler(f, BCAST, BOX, (uint16_t)k,
		                                               REAC_BOX_S1608_IN, NULL, REAC_SAMPLES_PER_PKT);
		reac_port_ear_feed(&e, 0, f, fn, &own, 1000 * MS + (uint64_t)k * 8 * MS);
	}
	CHECK(reac_port_ear_masters(&e, 5000 * MS, m, 4, &un) == 0 && !un, "a cold box's flood is a master");

	/* A DESK BESIDE THAT BOX is still heard, though its filler is not the proven peer's. */
	for (int k = 0; k < 40; k++)
		reac_port_ear_feed(&e, 0, f, desk(f, DESK, k % 4 == 0), &own, 5100 * MS + (uint64_t)k * 8 * MS);
	CHECK(reac_port_ear_masters(&e, 5450 * MS, m, 4, &un) == 1 && !memcmp(m[0].mac, DESK, 6),
	      "a desk beside a box is not heard");
	reac_port_ear_close(&e);

	/* A DESK THAT ENROLS A BOX broadcasts the box's own join back (captured: M-200, M-300,
	 * M-5000), and goes on as the master. A port that stood aside for it stays aside. */
	e.fd = -1;
	for (int k = 0; k < 400; k++) {
		static const uint8_t JOIN[34] = {
			0xcd, 0xea, 0x04, 0x03, 0x00, 0x14, 0x00, 0x02, 0x00, 0xfe, 0x0f, 0xf0,
			0x41, 0x0a, 0x00, 0x00, 0x12, 0x12, 0x01, 0x00, 0x06, 0x00, 0x01, 0x00,
			0x78, 0xf7 };
		const size_t dn = desk(f, DESK, k % 125 == 0);
		if (k == 130 || k == 131)
			memcpy(f + 16, JOIN, sizeof JOIN);
		reac_port_ear_feed(&e, 0, f, dn, &own, 1000 * MS + (uint64_t)k * 8 * MS);
		if (k == 129 || k == 132 || k == 399)
			CHECK(reac_port_ear_masters(&e, 1000 * MS + (uint64_t)k * 8 * MS, m, 4, &un) == 1 &&
			      m[0].kind == REAC_RIVAL_DESK,
			      "frame %d: a desk that enrolled a box is no master any more", k);
	}
	reac_port_ear_close(&e);

	/* EVERY PLACE TAKEN: a silent VLAN gives way, a live one does not. */
	for (int v = 1; v <= REAC_PORT_EAR_VIDS; v++)
		reac_port_ear_feed(&e, (uint16_t)v, f, desk(f, DESK, 1), &own, 1000 * MS);
	reac_port_ear_feed(&e, 100, f, desk(f, DESK, 1), &own, 1001 * MS);
	CHECK(reac_port_ear_crowded(&e, 1002 * MS) && !reac_port_ear_crowded(&e, 5000 * MS),
	      "a crowded port was not said, or was said for good");
	desk_streams(&e, 100, DESK, 8000 * MS);
	CHECK(reac_port_ear_masters(&e, 8100 * MS, m, 4, &un) == 1 && m[0].vid == 100, "no VLAN gave way");
	reac_port_ear_close(&e);

	printf(fails ? "FAIL %d\n" : "OK\n", fails);
	return fails != 0;
}
