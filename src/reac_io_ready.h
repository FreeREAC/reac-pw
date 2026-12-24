/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */
#ifndef REAC_IO_READY_H
#define REAC_IO_READY_H

#include <stdint.h>
#include <spa/support/loop.h>

/* Whether a socket callback has something to read: a frame, or the socket's own ERROR.
 *
 * An error is read exactly like a frame, and only reading it takes it off the socket. The
 * kernel puts ENETDOWN on a packet socket when its port goes down, and on one opened while
 * the port is down; epoll then reports SPA_IO_ERR without being asked, at once and for ever.
 * A callback that waits for SPA_IO_IN returns with the error still there, and the main loop
 * turns at 100 % of a core until a frame arrives, which on a silent wire is never (#178).
 *
 * PRE:  `mask` is what the loop handed the callback.
 * POST: true when the callback must drain its socket. */
static inline int reac_io_ready(uint32_t mask)
{
	return (mask & (SPA_IO_IN | SPA_IO_ERR)) != 0;
}

#endif
