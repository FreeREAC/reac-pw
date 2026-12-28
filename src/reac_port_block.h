/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */

/* reac_port_block: THE KERNEL DROPS EVERY FRAME THIS NETDEV IS ASKED TO SEND, whoever asks
 * (openmixer arbitration spec §2d). A `clsact` egress matchall drop, over rtnetlink with the
 * CAP_NET_ADMIN this daemon already holds. On a physical port it covers every VLAN on it,
 * because a VLAN netdev transmits through its parent.
 *
 * TWO DROPS, TOLD APART BY THEIR PREFERENCE, because they mean different things to whoever
 * finds them after a crash. The LATCH says "this port is a Listener" and outlives the daemon
 * on purpose. The HOLD is this daemon listening before it speaks, and is taken off when the
 * window ends, when its card is no longer a port of ours, and at a clean exit; the next daemon
 * takes off what a killed one left.
 *
 * WHAT IT DOES NOT COVER: a program that sends with PACKET_QDISC_BYPASS skips this hook. That
 * is why tx_packets is read beside it and a silent port is one whose tx_packets has not moved. */
#ifndef REAC_PORT_BLOCK_H
#define REAC_PORT_BLOCK_H

#include <stddef.h>
#include <stdint.h>

#define REAC_PORT_BLOCK_HANDLE 0x8819u

enum reac_port_block {
	REAC_PORT_BLOCK_LATCH = 1,   /* tc: `pref 1 handle 0x8819 matchall action drop` */
	REAC_PORT_BLOCK_HOLD  = 2,   /* tc: pref 2, the same                            */
};

/* Put the drop on (idempotent) or take it off (absent is success). 0, or -errno.
 * POST: off, with a filter in that place that is not our drop: it is left alone, and 0. */
int reac_port_block_set(int ifindex, enum reac_port_block which, int on);

/* Is it in the kernel now, and is it a drop? 1 yes, 0 no, -errno when that could not be
 * read. `packets` is what it has dropped since it was installed. */
int reac_port_block_read(int ifindex, enum reac_port_block which, uint64_t *packets);

/* One netdev as the kernel has it now. */
struct reac_port_link {
	int      ifindex;
	int      lower;       /* the port a VLAN netdev sits on; 0 when this is not a VLAN */
	uint16_t vid;         /* its VLAN id; 0 when it is not a VLAN                       */
	int      carrier;     /* the wire is up                                             */
	uint64_t tx_packets;
	char     alias[256];
};

/* 0, or -errno (-ENODEV: no such interface). */
int reac_port_link_read(const char *ifname, struct reac_port_link *l);

#endif
