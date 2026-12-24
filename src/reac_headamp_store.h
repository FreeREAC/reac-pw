// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* reac_headamp_store — the preamp values a client set on each box of a segment, kept in
 * memory for the life of the daemon and on disk past it (reac_headamp_saved.h says in which
 * text, and why).
 *
 * MAIN LOOP ONLY, AND IT NEVER WAITS FOR THE DISK. A write goes to a new file, is flushed,
 * and is renamed over the old one, so a half-written file is never read. Measured on the
 * development hosts (2026-12-23): on an idle NVMe disk the flush takes 4 ms; on a busy
 * array of spinning disks it took 23 s once, and even the open and the write took 0.9 s
 * once. So all of it runs on a thread of its own, one write a thread, and the main loop
 * only hands over the text and asks later how it went. The start is the exception: the file
 * is read before the segment's pacer exists, and the exit is the other: it waits, up to a
 * bound, while the pacer still runs.
 *
 * ONCE A SECOND AT MOST, AND ONLY WHEN SOMETHING CHANGED. A daemon that is killed loses the
 * last second of changes and no more. */
#ifndef REAC_HEADAMP_STORE_H
#define REAC_HEADAMP_STORE_H

#include <stdint.h>

#include "reac_headamp_saved.h"

/* The tick is every 200 ms, and a write starts this long after the last one started: at the
 * latest a second after the change. */
#define REAC_HEADAMP_STORE_EVERY_NS (800ull * 1000000ull)
/* A write that failed is tried again after this long. */
#define REAC_HEADAMP_STORE_RETRY_NS (10ull * 1000000000ull)
/* The longest an exit waits for the disk, all segments together. */
#define REAC_HEADAMP_STORE_EXIT_MS 5000

struct reac_headamp_stores;   /* the daemon's: a directory, and a store for each segment */
struct reac_headamp_store;    /* one segment's */

/* Before: dir is an absolute path, or "" or NULL when nothing names a place.
 * After:  the stores, with no segment in them and nothing touched on the disk yet; NULL
 *         only when there is no memory. */
struct reac_headamp_stores *reac_headamp_stores_new(const char *dir);

/* The store of the segment `ifname`, read from its file the first time it is asked for. The
 * first call of all makes the directory, and says once when it cannot be written.
 *
 * Before: st came from reac_headamp_stores_new, or is NULL.
 * After:  the store, the same one at every call with this name until the stores are closed;
 *         it is empty when there is no file or the file is refused, which the log then says
 *         by name. NULL when st is NULL, there is no memory, or the name is no file name. */
struct reac_headamp_store *reac_headamp_stores_get(struct reac_headamp_stores *st,
                                                   const char *ifname);

/* The values a master of this segment starts with (reac_headamp_saved_configure).
 *
 * Before: as reac_headamp_saved_configure; s may be NULL; out is not NULL.
 * After:  out holds the configured table for every box, and each stored box's own cells.
 *         With s NULL it holds the configured table only. */
void reac_headamp_store_start(struct reac_headamp_store *s,
                              const struct reac_headamp_setting *conf, int n_conf,
                              struct reac_headamp_bank *out);

/* A cell the door accepted for one box.
 *
 * Before: s may be NULL; mac48 is the box's address (reac_mac48_pack).
 * After:  the cell is in the store, and is on the disk after a tick or the close. A cell
 *         out of range, mac48 0 or a NULL s changes nothing. */
void reac_headamp_store_note(struct reac_headamp_store *s, uint64_t mac48, uint8_t ch,
                             uint8_t param, uint8_t value);

/* Before: now_ns is CLOCK_MONOTONIC and never goes back; st may be NULL.
 * After:  every write that ended was looked at and every write that is due was started.
 *         Nothing waited for a disk. */
void reac_headamp_stores_tick(struct reac_headamp_stores *st, uint64_t now_ns);

/* Write what is not written, and wait for it `wait_ms` at most.
 *
 * Before: no node uses a store after this call; st may be NULL.
 * After:  returns 0 and every change is on the disk (or there is no directory to put it
 *         in, which was said), or -1 and the log named the files that miss it. st is gone
 *         either way. */
int reac_headamp_stores_close(struct reac_headamp_stores *st, int wait_ms);

#endif /* REAC_HEADAMP_STORE_H */
