/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */

/* reac_libreac_sizes — ONE STEP ONLY, REMOVED WITH THE FLOOR AT libreac 1.14.0.
 *
 * libreac 1.14.0 gives reac_downstream_build and reac_decode the size of the caller's buffer (FreeREAC/libreac#75).
 * That change is tested on this repository's main before it is merged, and this repository is tested on the published
 * libreac. So for one step the calls here have to compile with both. They are written in the new form; this header
 * looks at the type of the function that <reac/...> declares and drops the size again for a libreac that has none.
 * A third form of either function does not compile.
 *
 * It says nothing about the packages: a reac-pw built with one libreac must not run with the other. */
#ifndef REAC_LIBREAC_SIZES_H
#define REAC_LIBREAC_SIZES_H

#include <stddef.h>
#include <stdint.h>

#include <reac/reac.h>
#include <reac/reac_decode.h>
#include <reac/reac_encode.h>

typedef int reac_build_sized(uint8_t *, size_t, float *const *, int, int, uint16_t, const uint8_t *);
typedef int reac_build_unsized(uint8_t *, float *const *, int, int, uint16_t, const uint8_t *);
typedef int reac_decode_sized(const uint8_t *, size_t, const struct reac_mode *, uint8_t *, size_t);
typedef int reac_decode_unsized(const uint8_t *, size_t, const struct reac_mode *, uint8_t *);

/* libreac's builder as it is from 1.14.0 on.
 * PRE:  `out` has room for `cap` bytes.
 * POST: what `build` returns; the size is held by libreac. */
static inline int reac_build_with_size(reac_build_sized *build, uint8_t *out, size_t cap, float *const *planar,
                                       int nch, int ns, uint16_t counter, const uint8_t *src)
{
	return build(out, cap, planar, nch, ns, counter, src);
}

/* The same call on a libreac without the size: it is held here.
 * PRE:  `out` has room for `cap` bytes.
 * POST: -1 and nothing written when a whole frame does not fit; what `build` returns otherwise. */
static inline int reac_build_without_size(reac_build_unsized *build, uint8_t *out, size_t cap, float *const *planar,
                                          int nch, int ns, uint16_t counter, const uint8_t *src)
{
	return cap < REAC_FRAME_BYTES ? -1 : build(out, planar, nch, ns, counter, src);
}

/* libreac's decoder as it is from 1.14.0 on.
 * PRE:  `raw` holds `len` bytes, `out` has room for `cap`.
 * POST: what `decode` returns; the size is held by libreac. */
static inline int reac_decode_with_size(reac_decode_sized *decode, const uint8_t *raw, size_t len,
                                        const struct reac_mode *mode, uint8_t *out, size_t cap)
{
	return decode(raw, len, mode, out, cap);
}

/* The same call on a libreac without the size: it is held here.
 * PRE:  `raw` holds `len` bytes, `out` has room for `cap`.
 * POST: -1 and nothing written when the audio of the widest frame does not fit; what `decode` returns otherwise. */
static inline int reac_decode_without_size(reac_decode_unsized *decode, const uint8_t *raw, size_t len,
                                           const struct reac_mode *mode, uint8_t *out, size_t cap)
{
	return cap < REAC_MAX_CHANNELS * REAC_SAMPLES_PER_PKT * REAC_RESOLUTION ? -1 : decode(raw, len, mode, out);
}

#define reac_downstream_build(out, cap, planar, nch, ns, counter, src) \
	_Generic(&reac_downstream_build, \
	         reac_build_sized *: reac_build_with_size, \
	         reac_build_unsized *: reac_build_without_size)(reac_downstream_build, out, cap, planar, nch, ns, counter, src)

#define reac_decode(raw, len, mode, out, cap) \
	_Generic(&reac_decode, \
	         reac_decode_sized *: reac_decode_with_size, \
	         reac_decode_unsized *: reac_decode_without_size)(reac_decode, raw, len, mode, out, cap)

#endif
