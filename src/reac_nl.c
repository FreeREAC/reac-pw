// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* See reac_nl.h. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "reac_nl.h"

#include <errno.h>
#include <sys/socket.h>
#include <unistd.h>

int reac_nl_talk(const void *req, size_t len, unsigned short want, char *buf, size_t cap,
                 const struct nlmsghdr **out)
{
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0)
		return -errno;
	int rc = -EIO;
	if (send(fd, req, len, 0) < 0) {
		rc = -errno;
		goto out;
	}
	for (;;) {
		ssize_t n = recv(fd, buf, cap, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			rc = n < 0 ? -errno : -EIO;
			goto out;
		}
		/* `n` stays signed: a last message whose length is not padded leaves it below
		 * 0, and NLMSG_OK on an unsigned cast of that would read on past the reply. */
		const struct nlmsghdr *nh = (const struct nlmsghdr *)buf;
		for (; NLMSG_OK(nh, n); nh = NLMSG_NEXT(nh, n)) {
			if (nh->nlmsg_type == NLMSG_ERROR) {
				const struct nlmsgerr *e = NLMSG_DATA(nh);
				/* An error too short to hold its code is no answer: its code
				 * would be read from past the message. */
				rc = nh->nlmsg_len < NLMSG_LENGTH(sizeof *e) ? -EIO : e->error;
				goto out;
			}
			if (out && nh->nlmsg_type == want) {
				*out = nh;
				rc = 0;
				goto out;
			}
		}
	}
out:
	close(fd);
	return rc;
}
