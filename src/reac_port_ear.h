/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */

/* reac_port_ear: IS SOMEBODY ELSE'S MASTER ON THIS PORT, UNTAGGED OR ON ANY VLAN?
 *
 * One socket on the PHYSICAL port, open as long as the port is watched, and it never sends.
 * It hears every VLAN whether or not a netdev exists for it: on 2026-12-16 the daemon knocked
 * untagged while the venue's master was on the wire, so a port is asked about as a whole.
 * What makes a peer a master is libreac's reac_hunt, one per VLAN; there is no second
 * classifier here.
 *
 * THE KERNEL HANDS OVER EVERY CONTROL FRAME AND ONE AUDIO-ONLY FRAME IN 64. A stream is 8000
 * frames a second per VLAN and almost all of them carry no control block, so an ear that read
 * them all would cost what a segment does. What proves a master is its control frames; the
 * sampled rest shows that it streams. */
#ifndef REAC_PORT_EAR_H
#define REAC_PORT_EAR_H

#include "reac_own_macs.h"
#include "reac_port_guard.h"
#include <reac/reac_hunt.h>
#include <stddef.h>
#include <stdint.h>

/* Untagged and 32 VLANs: twice what the daemon serves on one trunk. */
#define REAC_PORT_EAR_VIDS 33

struct reac_port_ear {
	int fd;                      /* -1 = shut */
	uint8_t mac[6];
	int own_said;
	int n;
	struct {
		uint16_t vid;
		uint64_t last_ns;
		struct reac_hunt *hunt;
	} v[REAC_PORT_EAR_VIDS];
	unsigned long frames;
	uint64_t crowded_ns;         /* when a VLAN with no room last went unheard, 0 = never */
};

/* 0, or -errno. `mac` is the port's own address. */
int  reac_port_ear_open(struct reac_port_ear *e, const char *port, const uint8_t mac[6]);
void reac_port_ear_close(struct reac_port_ear *e);

/* Read what is queued, at most a bounded batch. `own` are this host's addresses. */
void reac_port_ear_drain(struct reac_port_ear *e, const struct reac_own_macs *own, uint64_t now);

/* One frame as the wire carried it, its tag already read off. drain's own step, and the
 * door the unit test uses. */
void reac_port_ear_feed(struct reac_port_ear *e, uint16_t vid, const uint8_t *frame, size_t n,
                        const struct reac_own_macs *own, uint64_t now);

/* Every master on the port now, at most `max`. `*undecided` = one is there that has not said
 * what it is, or has not streamed long enough to be believed. */
int  reac_port_ear_masters(struct reac_port_ear *e, uint64_t now, struct reac_port_master *out,
                           int max, int *undecided);

/* Is there a VLAN on this port now that there is no room to listen to? A master on it would
 * go unheard, so the port is not known to be clear. */
int  reac_port_ear_crowded(const struct reac_port_ear *e, uint64_t now);

/* Forget everything heard: another cable may be on this port now. */
void reac_port_ear_forget(struct reac_port_ear *e);

#endif
