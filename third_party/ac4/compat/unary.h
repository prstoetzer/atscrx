/* get_unary() as in FFmpeg's unary.h
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AC4_COMPAT_UNARY_H
#define AC4_COMPAT_UNARY_H
#include "get_bits.h"

/* number of bits read before the stop bit (at most len) */
static inline int get_unary(GetBitContext *gb, int stop, int len)
{
    int i;
    for (i = 0; i < len && (int)get_bits1(gb) != stop; i++)
        ;
    return i;
}
static inline int get_unary_0_33(GetBitContext *gb) { return get_unary(gb, 0, 33); }
static inline int get_unary_0_9(GetBitContext *gb) { return get_unary(gb, 0, 9); }
#endif
