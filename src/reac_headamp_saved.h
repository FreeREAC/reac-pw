// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>

/* reac_headamp_saved — what one segment's stored preamp values say, and who wins.
 *
 * WITH THE SAME DAEMON RUNNING OR RESTARTED, THE SAME BOX RECEIVES THE SAME SCENE. The first
 * establishment after a start sends the box a complete scene, with the default for every
 * cell nobody set, so a daemon that forgets the cells a client set switches 48 V off at
 * every restart. They are kept. This module is the text they are kept in and the rule that
 * puts them beside the configured ones; reac_headamp_store.h is the part that touches a disk.
 *
 * AND ANOTHER BOX DOES NOT. The wire addresses a preamp by channel, and every box of one
 * model has the same channels, so a value kept for the segment would put 48 V on whatever is
 * plugged into the next box in that place, before a console has said a word. A stored cell
 * belongs to the MAC of the box it was set on (libreac's reac_headamp_bank); a box with none
 * starts with the configured table and the defaults, 48 V off, until a client sets it.
 *
 * THE TEXT, one file a segment, whole or not at all:
 *
 *     reac-pw-headamp 1
 *     box 00:40:ab:01:02:03 35:0=1,35:2=42
 *     box 00:40:ab:04:05:06 32:0=0
 *     conf 35:2=20
 *     sum 1a2b3c4d
 *
 * One `box` line for each box a client set a cell on, the one set last at the end; `conf`
 * the configured table (REAC_HEADAMP / --headamp) as it was when the file was written, which
 * is for every box; the cells in the spelling of reac.headamp.asserted; and `sum` the CRC-32
 * (IEEE 802.3) of every byte before its line. One table has ONE text: what this module does
 * not write itself, it does not read.
 *
 * PURE: no file, no clock, no PipeWire. Unit-testable offline, and the harness
 * fuzz/fuzz_saved.c drives it. */
#ifndef REAC_HEADAMP_SAVED_H
#define REAC_HEADAMP_SAVED_H

#include <stddef.h>
#include <stdint.h>

#include <reac/reac_headamp_bank.h>
#include <reac/reac_headamp_tx.h>   /* struct reac_headamp_setting */
#include "reac_headamp_state.h"     /* the cell list */

/* The version word this daemon writes, and the only one it reads. */
#define REAC_HEADAMP_SAVED_VERSION 1

/* The longest text a render produces, NUL included, and so the longest file read: a line
 * for each box and one for the configured table, and the two around them. */
#define REAC_HEADAMP_SAVED_MAX \
	((REAC_HEADAMP_BANK_BOXES + 1) * (REAC_HEADAMP_ASSERTED_MAX + 24) + 64)

/* Why a file is refused. It is always the whole file. */
enum reac_headamp_saved_fault {
	REAC_HEADAMP_SAVED_OK = 0,
	REAC_HEADAMP_SAVED_DAMAGED,        /* not this format, or the checksum does not match */
	REAC_HEADAMP_SAVED_VERSION_OTHER,  /* a version this daemon does not read             */
	REAC_HEADAMP_SAVED_OUT_OF_RANGE,   /* a cell no send table holds                      */
};

/* The fault in words, for the log: never NULL. */
const char *reac_headamp_saved_fault_text(enum reac_headamp_saved_fault f);

/* Read one file's text.
 *
 * Before: text holds len bytes (it need not be NUL-terminated); out is not NULL.
 * After:  REAC_HEADAMP_SAVED_OK and *out holds the boxes' cells and, in `every`, the
 *         configured ones; or a fault and *out is empty: no cell of a refused file is ever
 *         used. A text that is accepted is exactly what reac_headamp_saved_render makes of
 *         *out. */
enum reac_headamp_saved_fault reac_headamp_saved_parse(const char *text, size_t len,
                                                       struct reac_headamp_bank *out);

/* Write the text of `b`.
 *
 * Before: b and buf are not NULL, buflen >= REAC_HEADAMP_SAVED_MAX; each box of b has a
 *         cell, as reac_headamp_bank_set and this module leave every bank.
 * After:  the length written, NUL not counted; it is below REAC_HEADAMP_SAVED_MAX. */
size_t reac_headamp_saved_render(const struct reac_headamp_bank *b, char *buf, size_t buflen);

/* THE CONFIGURED TABLE BESIDE THE STORED CELLS, and who wins.
 *
 * The stored cell wins on its box, because it is what was set last. One exception: a
 * configured value that is new or was changed since `b` was written was set later still, so
 * it wins and that cell is forgotten on every box. A cell configured twice counts as its
 * last value.
 *
 * Before: b is not NULL; conf holds n_conf cells (NULL when 0).
 * After:  b->every is the configured table of this call and the overruled cells are gone; a
 *         box left with none is gone too. A second call with the same conf changes nothing. */
void reac_headamp_saved_configure(struct reac_headamp_bank *b,
                                  const struct reac_headamp_setting *conf, int n_conf);

/* THE DIRECTORY the files are in: $STATE_DIRECTORY when the service manager gives one (the
 * first of a colon-separated list), else $XDG_STATE_HOME/reac-pw, else
 * $HOME/.local/state/reac-pw. A value that is empty or not an absolute path is passed over.
 *
 * Before: buf has buflen bytes; each value may be NULL.
 * After:  0 and buf holds an absolute path, or -1 and buf holds "" (nothing names a place,
 *         or the path does not fit). */
int reac_headamp_saved_dir(char *buf, size_t buflen, const char *state_directory,
                           const char *xdg_state_home, const char *home);

#endif /* REAC_HEADAMP_SAVED_H */
