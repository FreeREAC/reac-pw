/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */

/* reac_nl: ONE RTNETLINK REQUEST AND ITS ANSWER.
 *
 * For a question or an order about one thing: an interface, a qdisc, a filter. A dump, whose
 * answer is many messages, is reac_link_owner.c's. */
#ifndef REAC_NL_H
#define REAC_NL_H

#include <linux/netlink.h>
#include <stddef.h>

/* Send `req` on a socket of its own and wait for the answer: an ACK (0) or a refusal
 * (-errno), or, when `out` is given, one message of type `want`, left in `buf` with `*out`
 * on it (0). 0, or -errno; -EIO for an answer that cannot be read. */
int reac_nl_talk(const void *req, size_t len, unsigned short want, char *buf, size_t cap,
                 const struct nlmsghdr **out);

#endif
