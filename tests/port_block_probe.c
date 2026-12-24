// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* The door of tests/port-block-drops-every-sender.sh onto reac_port_block.h.
 *   port-block-probe set <if> latch|hold on|off    exit 0, or prints the error
 *   port-block-probe read <if> latch|hold          `<present> <packets dropped>`
 *   port-block-probe link <if>                     `<lower> <vid> <carrier> <tx_packets>`
 *   port-block-probe in-use <if>                   `0` or `1`
 *   port-block-probe send <if> <n> [bypass]        n raw frames; prints how many the kernel took */
#include "reac_link_owner.h"
#include "reac_port_block.h"

#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

int main(int argc, char **argv)
{
	if (argc < 3)
		return 2;
	struct reac_port_link l;
	const int rc = reac_port_link_read(argv[2], &l);
	if (!strcmp(argv[1], "in-use")) {
		printf("%d\n", reac_link_port_in_use(argv[2]));
		return 0;
	}
	if (rc != 0) {
		printf("%s: %s\n", argv[2], strerror(-rc));
		return 1;
	}
	if (!strcmp(argv[1], "link")) {
		printf("%d %u %d %llu\n", l.lower, l.vid, l.carrier, (unsigned long long)l.tx_packets);
		return 0;
	}
	if (argc < 4)
		return 2;
	if (!strcmp(argv[1], "send")) {
		int fd = socket(AF_PACKET, SOCK_RAW, 0), one = 1, took = 0;
		struct sockaddr_ll to = { .sll_family = AF_PACKET, .sll_ifindex = l.ifindex,
		                          .sll_protocol = htons(0x8819), .sll_halen = 6 };
		unsigned char f[60] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2, 0, 0, 0, 0, 9, 0x88, 0x19 };
		if (argc > 4)
			setsockopt(fd, SOL_PACKET, PACKET_QDISC_BYPASS, &one, sizeof one);
		for (int i = 0; i < atoi(argv[3]); i++)
			took += sendto(fd, f, sizeof f, 0, (struct sockaddr *)&to, sizeof to) == sizeof f;
		printf("%d\n", took);
		return 0;
	}
	const enum reac_port_block which = strcmp(argv[3], "hold") ? REAC_PORT_BLOCK_LATCH
	                                                           : REAC_PORT_BLOCK_HOLD;
	if (!strcmp(argv[1], "read")) {
		uint64_t n;
		const int there = reac_port_block_read(l.ifindex, which, &n);
		printf("%d %llu\n", there, (unsigned long long)n);
		return 0;
	}
	if (!strcmp(argv[1], "set") && argc > 4) {
		const int e = reac_port_block_set(l.ifindex, which, !strcmp(argv[4], "on"));
		if (e)
			printf("%s\n", strerror(-e));
		return e != 0;
	}
	return 2;
}
