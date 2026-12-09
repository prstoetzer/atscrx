/*
 * Bounds-checked bitstream reader and Huffman (VLC) decoding with the
 * FFmpeg get_bits.h / vlc.h interface, as used by ac4dec.c.
 *
 * Reads past the end return zero bits (FFmpeg relies on zeroed padding for
 * the same effect); get_bits_left() goes negative so callers can tell.
 *
 * Copyright (c) 2026 atscrx contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef AC4_COMPAT_GET_BITS_H
#define AC4_COMPAT_GET_BITS_H

#include "ac4_compat.h"

typedef struct GetBitContext {
    const uint8_t *buffer;
    int size_in_bytes;
    int index;
    int size_in_bits;
    int size_in_bits_plus8;
} GetBitContext;

static inline int init_get_bits8(GetBitContext *s, const uint8_t *buffer, int byte_size)
{
    if (byte_size < 0 || byte_size > INT_MAX / 8 - 8 || !buffer) {
        memset(s, 0, sizeof(*s));
        return AVERROR_INVALIDDATA;
    }
    s->buffer = buffer;
    s->size_in_bytes = byte_size;
    s->index = 0;
    s->size_in_bits = byte_size * 8;
    s->size_in_bits_plus8 = byte_size * 8 + 8;
    return 0;
}

static inline int init_get_bits(GetBitContext *s, const uint8_t *buffer, int bit_size)
{
    int ret = init_get_bits8(s, buffer, (bit_size + 7) >> 3);
    if (ret >= 0)
        s->size_in_bits = bit_size;
    return ret;
}

/* the next n (0..32) bits, MSB first, without consuming them */
static inline uint32_t ac4_peek_bits(const GetBitContext *s, int n)
{
    if (n <= 0)
        return 0;
    const int idx = s->index;
    const int byte = idx >> 3;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v <<= 8;
        if (byte + i >= 0 && byte + i < s->size_in_bytes)
            v |= s->buffer[byte + i];
    }
    v <<= (idx & 7);
    return (uint32_t)(v >> (64 - n));
}

static inline void ac4_advance(GetBitContext *s, int n)
{
    /* like FFmpeg's skip_bits_long: stay within [0, size + 8 bits] */
    long long ni = (long long)s->index + n;
    if (ni < 0)
        ni = 0;
    /* FFmpeg's safe reader stops 8 bits past the end, so get_bits_left() can go negative */
    if (ni > (long long)s->size_in_bits_plus8)
        ni = (long long)s->size_in_bits_plus8;
    s->index = (int)ni;
}

static inline unsigned int get_bits(GetBitContext *s, int n)
{
    uint32_t v = ac4_peek_bits(s, n);
    ac4_advance(s, n);
    return v;
}

static inline unsigned int get_bits_long(GetBitContext *s, int n) { return get_bits(s, n); }
static inline unsigned int show_bits(const GetBitContext *s, int n) { return ac4_peek_bits(s, n); }
static inline unsigned int show_bits_long(const GetBitContext *s, int n) { return ac4_peek_bits(s, n); }
static inline unsigned int get_bits1(GetBitContext *s) { return get_bits(s, 1); }
static inline unsigned int show_bits1(const GetBitContext *s) { return ac4_peek_bits(s, 1); }
static inline void skip_bits(GetBitContext *s, int n) { ac4_advance(s, n); }
static inline void skip_bits1(GetBitContext *s) { ac4_advance(s, 1); }
static inline void skip_bits_long(GetBitContext *s, int n)
{
    int lo = -s->index, hi = s->size_in_bits_plus8 - s->index;
    ac4_advance(s, n < lo ? lo : n > hi ? hi : n);
}
static inline int get_sbits(GetBitContext *s, int n)
{
    if (n <= 0)
        return 0;
    uint32_t v = get_bits(s, n);
    return (int32_t)(v << (32 - n)) >> (32 - n);
}
static inline int get_sbits_long(GetBitContext *s, int n) { return get_sbits(s, n); }
static inline unsigned int get_bits_le(GetBitContext *s, int n) { return get_bits(s, n); }
static inline int get_bits_count(const GetBitContext *s) { return s->index; }
static inline int get_bits_left(const GetBitContext *s) { return s->size_in_bits - s->index; }
static inline const uint8_t *align_get_bits(GetBitContext *s)
{
    int n = (-get_bits_count(s)) & 7;
    if (n)
        skip_bits(s, n);
    return s->buffer + (s->index >> 3);
}
static inline int decode012(GetBitContext *gb)
{
    int n = get_bits1(gb);
    if (n == 0)
        return 0;
    return get_bits1(gb) + 1;
}

/* ---- VLC: a binary code tree; get_vlc2() walks it bit by bit.
 *      table[0] is the root. Inner nodes have child[] >= 1, leaves sym >= 0. */
typedef struct VLCElem {
    int32_t child[2];
    int32_t sym;
} VLCElem;

typedef struct VLC {
    int bits;
    VLCElem *table;
    int table_size, table_allocated;
} VLC;

#define VLC_INIT_USE_STATIC 1
#define VLC_INIT_STATIC_OVERLONG (2 | VLC_INIT_USE_STATIC)
#define VLC_INIT_INPUT_LE 4
#define VLC_INIT_OUTPUT_LE 8
#define VLC_INIT_LE (VLC_INIT_INPUT_LE | VLC_INIT_OUTPUT_LE)

int ff_vlc_init_sparse(VLC *vlc, int nb_bits, int nb_codes, const void *bits, int bits_wrap, int bits_size,
                       const void *codes, int codes_wrap, int codes_size, const void *symbols,
                       int symbols_wrap, int symbols_size, int flags);
void ff_vlc_free(VLC *vlc);

#define vlc_init(vlc, nb_bits, nb_codes, bits, bits_wrap, bits_size, codes, codes_wrap, codes_size, flags) \
    ff_vlc_init_sparse(vlc, nb_bits, nb_codes, bits, bits_wrap, bits_size, codes, codes_wrap, codes_size,  \
                       NULL, 0, 0, flags)

/* returns the code's index (symbol), or -1 for a bit pattern that is not a code */
static inline int get_vlc2(GetBitContext *s, const VLCElem *table, int bits, int max_depth)
{
    (void)bits;
    (void)max_depth;
    if (!table)
        return -1;
    int node = 0;
    for (int depth = 0; depth < 32; depth++) {
        if (table[node].sym >= 0)
            return table[node].sym;
        int next = table[node].child[get_bits1(s)];
        if (next <= 0)
            return -1;
        node = next;
    }
    return table[node].sym >= 0 ? table[node].sym : -1;
}

#endif /* AC4_COMPAT_GET_BITS_H */
