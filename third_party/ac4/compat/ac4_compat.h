/*
 * The small part of the FFmpeg/Librempeg internal API that the AC-4 decoder
 * (ac4dec.c, from Librempeg) uses, so it builds without libavcodec.
 *
 * Copyright (c) 2026 atscrx contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef AC4_COMPAT_H
#define AC4_COMPAT_H

/*
 * The decoder source keeps FFmpeg's names, but the functions here are
 * renamed for the linker: a program that also loads the real FFmpeg (the
 * app does, through libmpv) must never have FFmpeg's own av_malloc, av_log,
 * av_tx_init... replaced by these (on Linux an executable's symbols take
 * precedence over a shared library's). CMake also builds this library with
 * hidden visibility.
 */
#define av_bessel_i0 ac4c_av_bessel_i0
#define av_calloc ac4c_av_calloc
#define av_channel_layout_channel_from_index ac4c_av_channel_layout_channel_from_index
#define av_channel_layout_copy ac4c_av_channel_layout_copy
#define av_free ac4c_av_free
#define av_freep ac4c_av_freep
#define av_log ac4c_av_log
#define av_malloc ac4c_av_malloc
#define av_mallocz ac4c_av_mallocz
#define av_rescale ac4c_av_rescale
#define av_tx_init ac4c_av_tx_init
#define av_tx_uninit ac4c_av_tx_uninit
#define avpriv_float_dsp_alloc ac4c_avpriv_float_dsp_alloc
#define avpriv_report_missing_feature ac4c_avpriv_report_missing_feature
#define avpriv_request_sample ac4c_avpriv_request_sample
#define ff_get_buffer ac4c_ff_get_buffer
#define ff_kbd_window_init ac4c_ff_kbd_window_init
#define ff_vector_fmul_reverse_c ac4c_ff_vector_fmul_reverse_c
#define ff_vlc_free ac4c_ff_vlc_free
#define ff_vlc_init_sparse ac4c_ff_vlc_init_sparse

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#ifndef M_SQRT1_2
#define M_SQRT1_2 0.70710678118654752440
#endif
#ifndef M_SQRT2
#define M_SQRT2 1.41421356237309504880
#endif
#ifndef M_LN2
#define M_LN2 0.69314718055994530942
#endif

/* ---- attributes and macros (libavutil/attributes.h, macros.h, common.h) */
#define av_cold
#define av_unused __attribute__((unused))
#define av_always_inline inline __attribute__((always_inline))
#define av_const __attribute__((const))
#define av_pure __attribute__((pure))
#define av_noinline __attribute__((noinline))
#define av_unreachable(msg) __builtin_unreachable()
#define av_assume(cond) do { if (!(cond)) __builtin_unreachable(); } while (0)

#define FFMIN(a, b) ((a) > (b) ? (b) : (a))
#define FFMAX(a, b) ((a) > (b) ? (a) : (b))
#define FFMIN3(a, b, c) FFMIN(FFMIN(a, b), c)
#define FFMAX3(a, b, c) FFMAX(FFMAX(a, b), c)
#define FFABS(a) ((a) >= 0 ? (a) : (-(a)))
#define FFSIGN(a) ((a) > 0 ? 1 : -1)
#define FFDIFFSIGN(x, y) (((x) > (y)) - ((x) < (y)))
#define FFSWAP(type, a, b) do { type SWAP_tmp = b; b = a; a = SWAP_tmp; } while (0)
#define FF_ARRAY_ELEMS(a) (sizeof(a) / sizeof((a)[0]))
#define FFALIGN(x, a) (((x) + (a) - 1) & ~((a) - 1))
#define FFUDIV(a, b) (((a) > 0 ? (a) : (a) - (b) + 1) / (b))
#define FFUMOD(a, b) ((a) - (b) * FFUDIV(a, b))
#define MKTAG(a, b, c, d) ((unsigned)(a) | ((unsigned)(b) << 8) | ((unsigned)(c) << 16) | ((unsigned)(d) << 24))
#define AV_STRINGIFY(s) AV_TOSTRING(s)
#define AV_TOSTRING(s) #s

static inline int av_clip(int a, int amin, int amax) { return a < amin ? amin : a > amax ? amax : a; }
static inline float av_clipf(float a, float amin, float amax) { return a < amin ? amin : a > amax ? amax : a; }
static inline double av_clipd(double a, double amin, double amax) { return a < amin ? amin : a > amax ? amax : a; }
static inline int av_clip_uintp2(int a, int p) { return a & ~((1 << p) - 1) ? (~a) >> 31 & ((1 << p) - 1) : a; }
static inline int av_log2(unsigned v) { return v ? 31 - __builtin_clz(v) : 0; }
static inline int ff_log2(unsigned v) { return av_log2(v); }
static inline int av_popcount(uint32_t x) { return __builtin_popcount(x); }

#define AV_RB16(x) ((((const uint8_t *)(x))[0] << 8) | ((const uint8_t *)(x))[1])
#define AV_RB24(x) ((((const uint8_t *)(x))[0] << 16) | (((const uint8_t *)(x))[1] << 8) | ((const uint8_t *)(x))[2])
#define AV_RB32(x)                                                                                   \
    (((uint32_t)((const uint8_t *)(x))[0] << 24) | (((const uint8_t *)(x))[1] << 16) |                \
     (((const uint8_t *)(x))[2] << 8) | ((const uint8_t *)(x))[3])

/* ---- errors and logging (libavutil/error.h, log.h) */
#define FFERRTAG(a, b, c, d) (-(int)MKTAG(a, b, c, d))
#define AVERROR(e) (-(e))
#define AVERROR_INVALIDDATA FFERRTAG('I', 'N', 'D', 'A')
#define AVERROR_PATCHWELCOME FFERRTAG('P', 'A', 'W', 'E')
#define AVERROR_BUG FFERRTAG('B', 'U', 'G', '!')
#define AVERROR_EOF FFERRTAG('E', 'O', 'F', ' ')

#define AV_LOG_QUIET -8
#define AV_LOG_PANIC 0
#define AV_LOG_FATAL 8
#define AV_LOG_ERROR 16
#define AV_LOG_WARNING 24
#define AV_LOG_INFO 32
#define AV_LOG_VERBOSE 40
#define AV_LOG_DEBUG 48
#define AV_LOG_TRACE 56

void av_log(void *avcl, int level, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void avpriv_report_missing_feature(void *avc, const char *msg, ...) __attribute__((format(printf, 2, 3)));
void avpriv_request_sample(void *avc, const char *msg, ...) __attribute__((format(printf, 2, 3)));

/* ---- assertions: the decoder enables level-2 asserts; a failure abandons
 *      the current frame (see ac4_api.c) instead of aborting the program */
void ac4_assert_fail(const char *expr, const char *file, int line) __attribute__((noreturn));
#define av_assert0(cond) do { if (!(cond)) ac4_assert_fail(#cond, __FILE__, __LINE__); } while (0)
#define av_assert1(cond) av_assert0(cond)
#define av_assert2(cond) av_assert0(cond)

/* ---- memory (libavutil/mem.h, mem_internal.h) */
#define DECLARE_ALIGNED(n, t, v) t __attribute__((aligned(n))) v
#define DECLARE_ASM_ALIGNED(n, t, v) t __attribute__((aligned(n))) v
#define DECLARE_ASM_CONST(n, t, v) static const t __attribute__((aligned(n))) v
#define LOCAL_ALIGNED(a, t, v, ...) t __attribute__((aligned(a))) v __VA_ARGS__
#define LOCAL_ALIGNED_8(t, v, ...) LOCAL_ALIGNED(8, t, v, __VA_ARGS__)
#define LOCAL_ALIGNED_16(t, v, ...) LOCAL_ALIGNED(16, t, v, __VA_ARGS__)
#define LOCAL_ALIGNED_32(t, v, ...) LOCAL_ALIGNED(32, t, v, __VA_ARGS__)
#define LOCAL_ALIGNED_64(t, v, ...) LOCAL_ALIGNED(64, t, v, __VA_ARGS__)

void *av_malloc(size_t size);
void *av_mallocz(size_t size);
void *av_calloc(size_t nmemb, size_t size);
void av_free(void *ptr);
void av_freep(void *ptr);

/* ---- rational numbers (libavutil/rational.h, mathematics.h) */
typedef struct AVRational {
    int num, den;
} AVRational;
static inline double av_q2d(AVRational a) { return a.num / (double)a.den; }
int64_t av_rescale(int64_t a, int64_t b, int64_t c);
double av_bessel_i0(double x);

/* ---- channel layouts (libavutil/channel_layout.h) */
enum AVChannel {
    AV_CHAN_NONE = -1,
    AV_CHAN_FRONT_LEFT,
    AV_CHAN_FRONT_RIGHT,
    AV_CHAN_FRONT_CENTER,
    AV_CHAN_LOW_FREQUENCY,
    AV_CHAN_BACK_LEFT,
    AV_CHAN_BACK_RIGHT,
    AV_CHAN_FRONT_LEFT_OF_CENTER,
    AV_CHAN_FRONT_RIGHT_OF_CENTER,
    AV_CHAN_BACK_CENTER,
    AV_CHAN_SIDE_LEFT,
    AV_CHAN_SIDE_RIGHT,
    AV_CHAN_TOP_CENTER,
    AV_CHAN_TOP_FRONT_LEFT,
    AV_CHAN_TOP_FRONT_CENTER,
    AV_CHAN_TOP_FRONT_RIGHT,
    AV_CHAN_TOP_BACK_LEFT,
    AV_CHAN_TOP_BACK_CENTER,
    AV_CHAN_TOP_BACK_RIGHT,
    AV_CHAN_STEREO_LEFT = 29,
    AV_CHAN_STEREO_RIGHT,
    AV_CHAN_WIDE_LEFT,
    AV_CHAN_WIDE_RIGHT,
    AV_CHAN_SURROUND_DIRECT_LEFT,
    AV_CHAN_SURROUND_DIRECT_RIGHT,
    AV_CHAN_LOW_FREQUENCY_2,
    AV_CHAN_TOP_SIDE_LEFT,
    AV_CHAN_TOP_SIDE_RIGHT,
    AV_CHAN_BOTTOM_FRONT_CENTER,
    AV_CHAN_BOTTOM_FRONT_LEFT,
    AV_CHAN_BOTTOM_FRONT_RIGHT,
    AV_CHAN_SIDE_SURROUND_LEFT,
    AV_CHAN_SIDE_SURROUND_RIGHT,
    AV_CHAN_TOP_SURROUND_LEFT,
    AV_CHAN_TOP_SURROUND_RIGHT,
    AV_CHAN_BINAURAL_LEFT,
    AV_CHAN_BINAURAL_RIGHT,
};

enum AVChannelOrder {
    AV_CHANNEL_ORDER_UNSPEC,
    AV_CHANNEL_ORDER_NATIVE,
    AV_CHANNEL_ORDER_CUSTOM,
    AV_CHANNEL_ORDER_AMBISONIC,
};

#define AV_CH_FRONT_LEFT (1ULL << AV_CHAN_FRONT_LEFT)
#define AV_CH_FRONT_RIGHT (1ULL << AV_CHAN_FRONT_RIGHT)
#define AV_CH_FRONT_CENTER (1ULL << AV_CHAN_FRONT_CENTER)
#define AV_CH_LOW_FREQUENCY (1ULL << AV_CHAN_LOW_FREQUENCY)
#define AV_CH_BACK_LEFT (1ULL << AV_CHAN_BACK_LEFT)
#define AV_CH_BACK_RIGHT (1ULL << AV_CHAN_BACK_RIGHT)
#define AV_CH_FRONT_LEFT_OF_CENTER (1ULL << AV_CHAN_FRONT_LEFT_OF_CENTER)
#define AV_CH_FRONT_RIGHT_OF_CENTER (1ULL << AV_CHAN_FRONT_RIGHT_OF_CENTER)
#define AV_CH_BACK_CENTER (1ULL << AV_CHAN_BACK_CENTER)
#define AV_CH_SIDE_LEFT (1ULL << AV_CHAN_SIDE_LEFT)
#define AV_CH_SIDE_RIGHT (1ULL << AV_CHAN_SIDE_RIGHT)
#define AV_CH_TOP_CENTER (1ULL << AV_CHAN_TOP_CENTER)
#define AV_CH_TOP_FRONT_LEFT (1ULL << AV_CHAN_TOP_FRONT_LEFT)
#define AV_CH_TOP_FRONT_CENTER (1ULL << AV_CHAN_TOP_FRONT_CENTER)
#define AV_CH_TOP_FRONT_RIGHT (1ULL << AV_CHAN_TOP_FRONT_RIGHT)
#define AV_CH_TOP_BACK_LEFT (1ULL << AV_CHAN_TOP_BACK_LEFT)
#define AV_CH_TOP_BACK_CENTER (1ULL << AV_CHAN_TOP_BACK_CENTER)
#define AV_CH_TOP_BACK_RIGHT (1ULL << AV_CHAN_TOP_BACK_RIGHT)
#define AV_CH_WIDE_LEFT (1ULL << AV_CHAN_WIDE_LEFT)
#define AV_CH_WIDE_RIGHT (1ULL << AV_CHAN_WIDE_RIGHT)
#define AV_CH_LOW_FREQUENCY_2 (1ULL << AV_CHAN_LOW_FREQUENCY_2)
#define AV_CH_TOP_SIDE_LEFT (1ULL << AV_CHAN_TOP_SIDE_LEFT)
#define AV_CH_TOP_SIDE_RIGHT (1ULL << AV_CHAN_TOP_SIDE_RIGHT)

#define AV_CH_LAYOUT_MONO (AV_CH_FRONT_CENTER)
#define AV_CH_LAYOUT_STEREO (AV_CH_FRONT_LEFT | AV_CH_FRONT_RIGHT)
#define AV_CH_LAYOUT_SURROUND (AV_CH_LAYOUT_STEREO | AV_CH_FRONT_CENTER)
#define AV_CH_LAYOUT_5POINT0 (AV_CH_LAYOUT_SURROUND | AV_CH_SIDE_LEFT | AV_CH_SIDE_RIGHT)
#define AV_CH_LAYOUT_5POINT1 (AV_CH_LAYOUT_5POINT0 | AV_CH_LOW_FREQUENCY)
#define AV_CH_LAYOUT_7POINT0 (AV_CH_LAYOUT_5POINT0 | AV_CH_BACK_LEFT | AV_CH_BACK_RIGHT)
#define AV_CH_LAYOUT_7POINT1 (AV_CH_LAYOUT_5POINT1 | AV_CH_BACK_LEFT | AV_CH_BACK_RIGHT)
#define AV_CH_LAYOUT_7POINT0_FRONT \
    (AV_CH_LAYOUT_5POINT0 | AV_CH_FRONT_LEFT_OF_CENTER | AV_CH_FRONT_RIGHT_OF_CENTER)

typedef struct AVChannelLayout {
    enum AVChannelOrder order;
    int nb_channels;
    union {
        uint64_t mask;
        void *map;
    } u;
    void *opaque;
} AVChannelLayout;

#define AV_CHANNEL_LAYOUT_MASK(nb, m) \
    { .order = AV_CHANNEL_ORDER_NATIVE, .nb_channels = (nb), .u = { .mask = (m) }, .opaque = NULL }
#define AV_CHANNEL_LAYOUT_MONO AV_CHANNEL_LAYOUT_MASK(1, AV_CH_LAYOUT_MONO)
#define AV_CHANNEL_LAYOUT_STEREO AV_CHANNEL_LAYOUT_MASK(2, AV_CH_LAYOUT_STEREO)
#define AV_CHANNEL_LAYOUT_SURROUND AV_CHANNEL_LAYOUT_MASK(3, AV_CH_LAYOUT_SURROUND)
#define AV_CHANNEL_LAYOUT_5POINT0 AV_CHANNEL_LAYOUT_MASK(5, AV_CH_LAYOUT_5POINT0)
#define AV_CHANNEL_LAYOUT_5POINT1 AV_CHANNEL_LAYOUT_MASK(6, AV_CH_LAYOUT_5POINT1)
#define AV_CHANNEL_LAYOUT_7POINT0 AV_CHANNEL_LAYOUT_MASK(7, AV_CH_LAYOUT_7POINT0)
#define AV_CHANNEL_LAYOUT_7POINT1 AV_CHANNEL_LAYOUT_MASK(8, AV_CH_LAYOUT_7POINT1)
#define AV_CHANNEL_LAYOUT_7POINT0_FRONT AV_CHANNEL_LAYOUT_MASK(7, AV_CH_LAYOUT_7POINT0_FRONT)

int av_channel_layout_copy(AVChannelLayout *dst, const AVChannelLayout *src);
enum AVChannel av_channel_layout_channel_from_index(const AVChannelLayout *channel_layout, unsigned int idx);

/* ---- codec context, frames, packets (only what ac4dec.c touches) */
enum AVSampleFormat { AV_SAMPLE_FMT_NONE = -1, AV_SAMPLE_FMT_FLTP = 8 };
#define AV_CODEC_FLAG_BITEXACT (1 << 23)
#define AV_FRAME_FLAG_KEY (1 << 1)

typedef struct AVClass AVClass;

typedef struct AVCodecContext {
    void *priv_data;
    void *opaque;  /* the Ac4Dec that owns this context */
    enum AVSampleFormat sample_fmt;
    int sample_rate;
    AVChannelLayout ch_layout;
    int flags;
    int audio_service_type;
} AVCodecContext;

typedef struct AVFrame {
    uint8_t **extended_data;
    int nb_samples;
    int flags;
} AVFrame;

typedef struct AVPacket {
    const uint8_t *data;
    int size;
} AVPacket;

int ff_get_buffer(AVCodecContext *avctx, AVFrame *frame, int flags);

/* ---- float DSP (libavutil/float_dsp.h) */
typedef struct AVFloatDSPContext {
    void (*vector_fmul)(float *dst, const float *src0, const float *src1, int len);
    void (*vector_fmul_reverse)(float *dst, const float *src0, const float *src1, int len);
    float (*scalarproduct_float)(const float *v1, const float *v2, int len);
} AVFloatDSPContext;
AVFloatDSPContext *avpriv_float_dsp_alloc(int strict);
void ff_vector_fmul_reverse_c(float *dst, const float *src0, const float *src1, int len);

/* ---- transforms (libavutil/tx.h): only the full inverse MDCT is provided */
typedef struct AVTXContext AVTXContext;
typedef void (*av_tx_fn)(AVTXContext *s, void *out, void *in, ptrdiff_t stride);
enum AVTXType { AV_TX_FLOAT_FFT = 0, AV_TX_FLOAT_MDCT = 1 };
#define AV_TX_INPLACE (1ULL << 0)
#define AV_TX_UNALIGNED (1ULL << 1)
#define AV_TX_FULL_IMDCT (1ULL << 2)
int av_tx_init(AVTXContext **ctx, av_tx_fn *tx, enum AVTXType type, int inv, int len, const void *scale,
               uint64_t flags);
void av_tx_uninit(AVTXContext **ctx);

/* ---- KBD window (libavcodec/kbdwin.h) */
#define FF_KBD_WINDOW_MAX 2048
void ff_kbd_window_init(float *window, float alpha, int n);

/* ---- one-time initialisation (libavutil/thread.h) */
#include <pthread.h>
#define AVOnce pthread_once_t
#define AV_ONCE_INIT PTHREAD_ONCE_INIT
#define ff_thread_once(control, routine) pthread_once(control, routine)

/* ---- sorting (libavutil/qsort.h): the comparators take const void * */
#define AV_QSORT(p, num, type, cmp) qsort((p), (num), sizeof(type), (cmp))

/* ---- options: the decoder's AVOption table is not compiled (AC4_STANDALONE) */
#define LIBAVUTIL_VERSION_INT 0

#endif /* AC4_COMPAT_H */
