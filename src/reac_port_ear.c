// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* See reac_port_ear.h. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "reac_port_ear.h"
#include "reac_facts_pw.h"

#include <reac/reac.h>
#include <reac/reac_ctrlblk.h>
#include <reac/reac_packet_socket.h>
#include <reac/transport/reac_topo.h>

#include <errno.h>
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#define EAR_BATCH   512
#define EAR_SAMPLE  64u          /* a power of two */
#define EAR_RCVBUF  (1024 * 1024)

/* REAC with a control type: whole. REAC filler: one in EAR_SAMPLE. A tag left in the bytes
 * (a NIC that does not strip it, or QinQ): whole, and read in feed_classified. The rest: never
 * copied. */
static struct sock_filter ear_bpf[] = {
	{ BPF_LD  | BPF_H   | BPF_ABS, 0, 0, ETH_ALEN * 2 },
	{ BPF_JMP | BPF_JEQ | BPF_K,   2, 0, REAC_ETHERTYPE },
	{ BPF_JMP | BPF_JEQ | BPF_K,   5, 0, ETH_P_8021Q },
	{ BPF_JMP | BPF_JEQ | BPF_K,   4, 5, ETH_P_8021AD },
	{ BPF_LD  | BPF_H   | BPF_ABS, 0, 0, REAC_TYPED_BLOCK_OFF },
	{ BPF_JMP | BPF_JEQ | BPF_K,   0, 2, 0 },
	{ BPF_LD  | BPF_W   | BPF_ABS, 0, 0, (unsigned)(SKF_AD_OFF + SKF_AD_RANDOM) },
	{ BPF_JMP | BPF_JSET | BPF_K,  1, 0, EAR_SAMPLE - 1 },
	{ BPF_RET | BPF_K,             0, 0, 0x40000 },
	{ BPF_RET | BPF_K,             0, 0, 0 },
};

int reac_port_ear_open(struct reac_port_ear *e, const char *port, const uint8_t mac[6])
{
	memset(e, 0, sizeof *e);
	e->fd = -1;
	if (mac)
		memcpy(e->mac, mac, 6);
	const unsigned idx = if_nametoindex(port);
	if (!idx)
		return -ENODEV;
	/* DEAF UNTIL IT IS BOUND, filter first (libreac reac_packet_socket.h): a socket live
	 * before its bind hears every other port, and here that would silence this one. */
	const int fd = reac_packet_socket_deaf(SOCK_NONBLOCK | SOCK_CLOEXEC);
	if (fd < 0)
		return -errno;
	const struct sock_fprog prog = { .len = sizeof ear_bpf / sizeof ear_bpf[0], .filter = ear_bpf };
	const int on = 1, buf = EAR_RCVBUF;
	const struct packet_mreq mr = { .mr_ifindex = (int)idx, .mr_type = PACKET_MR_PROMISC };
	/* PROMISCUOUS, because a NIC that filters VLANs in hardware drops the ones no netdev
	 * asked for, and a master there is the one we are listening for. */
	if (setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &prog, sizeof prog) != 0 ||
	    setsockopt(fd, SOL_PACKET, PACKET_AUXDATA, &on, sizeof on) != 0 ||
	    setsockopt(fd, SOL_PACKET, PACKET_IGNORE_OUTGOING, &on, sizeof on) != 0 ||
	    setsockopt(fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mr, sizeof mr) != 0 ||
	    reac_packet_socket_bind(fd, (int)idx, ETH_P_ALL) != 0) {
		const int err = errno;
		close(fd);
		return -err;
	}
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);   /* best effort */
	e->fd = fd;
	return 0;
}

void reac_port_ear_forget(struct reac_port_ear *e)
{
	for (int i = 0; i < e->n; i++)
		free(e->v[i].hunt);
	memset(e->v, 0, sizeof e->v);
	e->n = 0;
	e->crowded_ns = 0;
}

void reac_port_ear_close(struct reac_port_ear *e)
{
	reac_port_ear_forget(e);
	if (e->fd >= 0)
		close(e->fd);
	e->fd = -1;
}

static struct reac_hunt *hunt_for(struct reac_port_ear *e, uint16_t vid, uint64_t now)
{
	int at = -1;
	for (int i = 0; i < e->n; i++)
		if (e->v[i].vid == vid) {
			e->v[i].last_ns = now;
			return e->v[i].hunt;
		}
	if (e->n < REAC_PORT_EAR_VIDS) {
		struct reac_hunt *h = malloc(sizeof *h);
		if (!h)
			return NULL;
		at = e->n++;
		e->v[at].hunt = h;
	} else {
		/* Full: a VLAN silent past libreac's own staleness bar gives its place up. */
		for (int i = 0; i < e->n && at < 0; i++)
			if (now > e->v[i].last_ns && now - e->v[i].last_ns > REAC_DISCO_STALE_NS)
				at = i;
		if (at < 0) {
			e->crowded_ns = now;
			return NULL;
		}
	}
	e->v[at].vid = vid;
	e->v[at].last_ns = now;
	reac_hunt_init(e->v[at].hunt, e->mac, now);
	return e->v[at].hunt;
}

void reac_port_ear_feed(struct reac_port_ear *e, uint16_t vid, const uint8_t *frame, size_t n,
                        const struct reac_own_macs *own, uint64_t now)
{
	e->frames++;
	/* Our own stream, mirrored back or looped, is nobody's master (#8). */
	if (own && reac_own_echo_screen(own, &e->own_said, frame, n) != REAC_OWN_ECHO_NONE)
		return;
	struct reac_hunt *h = hunt_for(e, vid, now);
	if (h)
		reac_hunt_observe(h, frame, n, now, NULL);
}

/* WHICH VLAN is libreac's one rule (reac_topo_classify); what is left here is taking a tag
 * the driver left in the bytes out of them, so the hunt reads the frame it knows. */
static void feed_classified(struct reac_port_ear *e, uint8_t *f, size_t n, int tci_valid,
                            uint16_t tci, const struct reac_own_macs *own, uint64_t now)
{
	const size_t at = ETH_ALEN * 2;
	uint16_t vid = 0;
	const enum reac_topo_kind kind = reac_topo_classify(f, n, tci_valid, tci, &vid);
	if (kind != REAC_TOPO_TAGGED && kind != REAC_TOPO_UNTAGGED)
		return;
	while (((unsigned)f[at] << 8 | f[at + 1]) != REAC_ETHERTYPE) {
		memmove(f + at, f + at + 4, n - at - 4);
		n -= 4;
	}
	reac_port_ear_feed(e, vid, f, n, own, now);
}

void reac_port_ear_drain(struct reac_port_ear *e, const struct reac_own_macs *own, uint64_t now)
{
	for (int i = 0; e->fd >= 0 && i < EAR_BATCH; i++) {
		uint8_t frame[2048];
		union {
			struct cmsghdr align;
			uint8_t b[CMSG_SPACE(sizeof(struct tpacket_auxdata))];
		} ctl;
		struct iovec iov = { .iov_base = frame, .iov_len = sizeof frame };
		struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
		                      .msg_control = &ctl, .msg_controllen = sizeof ctl };
		const ssize_t n = recvmsg(e->fd, &msg, 0);
		if (n < 0)
			return;
		uint16_t tci = 0;
		int valid = 0;
		for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
			struct tpacket_auxdata aux;
			if (c->cmsg_level != SOL_PACKET || c->cmsg_type != PACKET_AUXDATA)
				continue;
			memcpy(&aux, CMSG_DATA(c), sizeof aux);
			if (aux.tp_status & TP_STATUS_VLAN_VALID) {
				tci = aux.tp_vlan_tci;
				valid = 1;
			}
		}
		feed_classified(e, frame, (size_t)n, valid, tci, own, now);
	}
}

int reac_port_ear_masters(struct reac_port_ear *e, uint64_t now, struct reac_port_master *out,
                          int max, int *undecided)
{
	int got = 0;
	*undecided = 0;
	for (int i = 0; i < e->n; i++) {
		struct reac_hunt *h = e->v[i].hunt;
		reac_hunt_step(h, now);
		if (h->arb.state != REAC_SEGMENT_FOREIGN || !h->arb.have_mac)
			continue;
		if (h->verdict != REAC_HUNT_SLAVE && h->verdict != REAC_HUNT_REFUSED) {
			*undecided = 1;
			continue;
		}
		if (got < max) {
			memcpy(out[got].mac, h->arb.mac, 6);
			out[got].vid = e->v[i].vid;
			out[got++].kind = h->arb.rival;
		}
	}
	return got;
}

int reac_port_ear_crowded(const struct reac_port_ear *e, uint64_t now)
{
	return e->crowded_ns && (now <= e->crowded_ns || now - e->crowded_ns <= REAC_PORT_WINDOW_NS);
}
