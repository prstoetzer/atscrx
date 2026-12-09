/*
 * Implementations behind compat/ac4_compat.h: logging, memory, channel
 * layouts, frame buffers, float DSP, KBD windows, Huffman trees and the
 * inverse MDCT, matching the FFmpeg/Librempeg definitions ac4dec.c expects.
 *
 * Copyright (c) 2026 atscrx contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <complex.h>
#include <stdarg.h>

#include "compat/ac4_compat.h"
#include "compat/get_bits.h"

/* ------------------------------------------------------------------ logging */

int ac4_log_level = AV_LOG_QUIET;  /* raised by ac4dec_set_log_level() */

void av_log(void *avcl, int level, const char *fmt, ...)
{
    (void)avcl;
    if (level > ac4_log_level)
        return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[ac4] ");
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

void avpriv_report_missing_feature(void *avc, const char *msg, ...)
{
    (void)avc;
    if (ac4_log_level < AV_LOG_WARNING)
        return;
    va_list ap;
    va_start(ap, msg);
    fprintf(stderr, "[ac4] not supported: ");
    vfprintf(stderr, msg, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

void avpriv_request_sample(void *avc, const char *msg, ...)
{
    (void)avc;
    if (ac4_log_level < AV_LOG_WARNING)
        return;
    va_list ap;
    va_start(ap, msg);
    fprintf(stderr, "[ac4] unusual stream: ");
    vfprintf(stderr, msg, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

/* ------------------------------------------------------------------- memory */

void *av_malloc(size_t size) { return malloc(size ? size : 1); }
void *av_mallocz(size_t size) { return calloc(1, size ? size : 1); }
void *av_calloc(size_t nmemb, size_t size) { return calloc(nmemb ? nmemb : 1, size ? size : 1); }
void av_free(void *ptr) { free(ptr); }
void av_freep(void *arg)
{
    void **p = (void **)arg;
    free(*p);
    *p = NULL;
}

/* ------------------------------------------------------------------- maths */

int64_t av_rescale(int64_t a, int64_t b, int64_t c)
{
    /* round to nearest, halves away from zero (AV_ROUND_NEAR_INF); the
     * decoder only rescales small positive sample rates */
    if (c <= 0)
        return INT64_MIN;
    if (a < 0)
        return -av_rescale(-a, b, c);
    return (int64_t)(((__int128)a * b + c / 2) / c);
}

static double eval_poly(const double *coeff, int size, double x)
{
    double sum = coeff[size - 1];
    for (int i = size - 2; i >= 0; --i) {
        sum *= x;
        sum += coeff[i];
    }
    return sum;
}

/* Modified Bessel function of the first kind, order zero (as libavutil:
 * Blair and Edwards' minimax rational approximations) */
double av_bessel_i0(double x)
{
    static const double p1[] = {
        -2.2335582639474375249e+15, -5.5050369673018427753e+14, -3.2940087627407749166e+13,
        -8.4925101247114157499e+11, -1.1912746104985237192e+10, -1.0313066708737980747e+08,
        -5.9545626019847898221e+05, -2.4125195876041896775e+03, -7.0935347449210549190e+00,
        -1.5453977791786851041e-02, -2.5172644670688975051e-05, -3.0517226450451067446e-08,
        -2.6843448573468483278e-11, -1.5982226675653184646e-14, -5.2487866627945699800e-18,
    };
    static const double q1[] = {
        -2.2335582639474375245e+15, 7.8858692566751002988e+12, -1.2207067397808979846e+10,
        1.0377081058062166144e+07,  -4.8527560179962773045e+03, 1.0,
    };
    static const double p2[] = {
        -2.2210262233306573296e-04, 1.3067392038106924055e-02, -4.4700805721174453923e-01,
        5.5674518371240761397e+00,  -2.3517945679239481621e+01, 3.1611322818701131207e+01,
        -9.6090021968656180000e+00,
    };
    static const double q2[] = {
        -5.5194330231005480228e-04, 3.2547697594819615062e-02, -1.1151759188741312645e+00,
        1.3982595353892851542e+01,  -6.0228002066743340583e+01, 8.5539563258012929600e+01,
        -3.1446690275135491500e+01, 1.0,
    };
    if (x == 0)
        return 1.0;
    x = fabs(x);
    if (x <= 15) {
        double y = x * x;
        return eval_poly(p1, (int)FF_ARRAY_ELEMS(p1), y) / eval_poly(q1, (int)FF_ARRAY_ELEMS(q1), y);
    }
    double y = 1 / x - 1.0 / 15;
    double r = eval_poly(p2, (int)FF_ARRAY_ELEMS(p2), y) / eval_poly(q2, (int)FF_ARRAY_ELEMS(q2), y);
    return exp(x) / sqrt(x) * r;
}

/* Kaiser-Bessel-derived window: the n-sample rising half (as libavcodec) */
void ff_kbd_window_init(float *window, float alpha, int n)
{
    double sum = 0.0, scale = 0.0;
    double temp[FF_KBD_WINDOW_MAX / 2 + 1];
    double alpha2 = 4 * (alpha * M_PI / n) * (alpha * M_PI / n);
    int i;

    av_assert0(n <= FF_KBD_WINDOW_MAX);
    for (i = 0; i <= n / 2; i++) {
        double tmp = i * (n - i) * alpha2;
        temp[i] = av_bessel_i0(sqrt(tmp));
        scale += temp[i] * (1 + (i && i < n / 2));
    }
    scale = 1.0 / (scale + 1);
    for (i = 0; i <= n / 2; i++) {
        sum += temp[i];
        window[i] = (float)sqrt(sum * scale);
    }
    for (; i < n; i++) {
        sum += temp[n - i];
        window[i] = (float)sqrt(sum * scale);
    }
}

/* ---------------------------------------------------------- channel layouts */

int av_channel_layout_copy(AVChannelLayout *dst, const AVChannelLayout *src)
{
    *dst = *src;
    return 0;
}

enum AVChannel av_channel_layout_channel_from_index(const AVChannelLayout *l, unsigned int idx)
{
    if (l->order != AV_CHANNEL_ORDER_NATIVE || idx >= (unsigned)l->nb_channels)
        return AV_CHAN_NONE;
    for (int b = 0; b < 64; b++)
        if (l->u.mask & (1ULL << b)) {
            if (idx == 0)
                return (enum AVChannel)b;
            idx--;
        }
    return AV_CHAN_NONE;
}

/* ---------------------------------------------------------------- float DSP */

static void vector_fmul_c(float *dst, const float *src0, const float *src1, int len)
{
    for (int i = 0; i < len; i++)
        dst[i] = src0[i] * src1[i];
}

void ff_vector_fmul_reverse_c(float *dst, const float *src0, const float *src1, int len)
{
    src1 += len - 1;
    for (int i = 0; i < len; i++)
        dst[i] = src0[i] * src1[-i];
}

static float scalarproduct_float_c(const float *v1, const float *v2, int len)
{
    float p = 0.0f;
    for (int i = 0; i < len; i++)
        p += v1[i] * v2[i];
    return p;
}

AVFloatDSPContext *avpriv_float_dsp_alloc(int strict)
{
    (void)strict;
    AVFloatDSPContext *f = av_mallocz(sizeof(*f));
    if (!f)
        return NULL;
    f->vector_fmul = vector_fmul_c;
    f->vector_fmul_reverse = ff_vector_fmul_reverse_c;
    f->scalarproduct_float = scalarproduct_float_c;
    return f;
}

/* -------------------------------------------------------------- Huffman/VLC */

static int vlc_add_node(VLC *vlc)
{
    if (vlc->table_size == vlc->table_allocated) {
        int n = vlc->table_allocated ? vlc->table_allocated * 2 : 64;
        VLCElem *t = realloc(vlc->table, (size_t)n * sizeof(*t));
        if (!t)
            return -1;
        vlc->table = t;
        vlc->table_allocated = n;
    }
    VLCElem *e = &vlc->table[vlc->table_size];
    e->child[0] = e->child[1] = 0;
    e->sym = -1;
    return vlc->table_size++;
}

static uint32_t vlc_get(const void *table, int wrap, int size, int i)
{
    const uint8_t *p = (const uint8_t *)table + (size_t)i * wrap;
    switch (size) {
    case 1: return *p;
    case 2: return *(const uint16_t *)p;
    default: return *(const uint32_t *)p;
    }
}

int ff_vlc_init_sparse(VLC *vlc, int nb_bits, int nb_codes, const void *bits, int bits_wrap, int bits_size,
                       const void *codes, int codes_wrap, int codes_size, const void *symbols,
                       int symbols_wrap, int symbols_size, int flags)
{
    (void)flags;
    memset(vlc, 0, sizeof(*vlc));
    vlc->bits = nb_bits;
    if (vlc_add_node(vlc) < 0)
        return AVERROR(ENOMEM);
    for (int i = 0; i < nb_codes; i++) {
        uint32_t len = vlc_get(bits, bits_wrap, bits_size, i);
        if (!len)
            continue;
        uint32_t code = vlc_get(codes, codes_wrap, codes_size, i);
        if (len > 32 || (len < 32 && code >= (1u << len))) {
            av_log(NULL, AV_LOG_ERROR, "invalid VLC code %u/%u\n", code, len);
            ff_vlc_free(vlc);
            return AVERROR(EINVAL);
        }
        int sym = symbols ? (int)vlc_get(symbols, symbols_wrap, symbols_size, i) : i;
        int node = 0;
        for (int b = (int)len - 1; b >= 0; b--) {
            int bit = (code >> b) & 1;
            if (vlc->table[node].sym >= 0) {
                av_log(NULL, AV_LOG_ERROR, "VLC code %d is a prefix of another\n", vlc->table[node].sym);
                ff_vlc_free(vlc);
                return AVERROR(EINVAL);
            }
            int next = vlc->table[node].child[bit];
            if (!next) {
                next = vlc_add_node(vlc);
                if (next < 0) {
                    ff_vlc_free(vlc);
                    return AVERROR(ENOMEM);
                }
                vlc->table[node].child[bit] = next;
            }
            node = next;
        }
        if (vlc->table[node].child[0] || vlc->table[node].child[1] || vlc->table[node].sym >= 0) {
            av_log(NULL, AV_LOG_ERROR, "duplicate VLC code for %d\n", sym);
            ff_vlc_free(vlc);
            return AVERROR(EINVAL);
        }
        vlc->table[node].sym = sym;
    }
    return 0;
}

void ff_vlc_free(VLC *vlc)
{
    free(vlc->table);
    memset(vlc, 0, sizeof(*vlc));
}

/* ------------------------------------------------------------ inverse MDCT
 *
 * FFmpeg's AV_TX_FLOAT_MDCT inverse with AV_TX_FULL_IMDCT, for len = N
 * coefficients, writes 2N samples
 *
 *     out[n] = -scale * sum_k X[k] cos(pi/N (n + 1/2 + N/2)(k + 1/2))
 *
 * (its naive reference transform, tx_template.c, with the full-length
 * mirroring). This computes the same through a DCT-IV, done with an
 * N/2-point complex FFT (mixed radix 2/3/4/5, so 1920 or 1536 work too).
 */

typedef double complex cplx;

struct AVTXContext {
    int n;          /* coefficients */
    int m;          /* FFT length, n / 2 */
    double scale;
    cplx *pre, *post, *tw, *buf, *tmp;
    int *factors;
    int nfactors;
    double *u;      /* DCT-IV output */
};

/* recursive decimation-in-time FFT: out[k] = sum_j in[j*stride] e^{-2 pi i jk/len} */
static void fft_rec(const struct AVTXContext *c, cplx *out, const cplx *in, int len, int stride, int fi)
{
    if (len == 1) {
        out[0] = in[0];
        return;
    }
    const int p = c->factors[fi];
    const int q = len / p;
    for (int r = 0; r < p; r++)
        fft_rec(c, out + r * q, in + r * stride, q, stride * p, fi + 1);
    /* twiddles e^{-2 pi i / len} come from the length-m table: step m / len */
    const int tstep = c->m / len;
    cplx t[8];
    for (int k = 0; k < q; k++) {
        for (int r = 0; r < p; r++) {
            const int e = (r * k * tstep) % c->m;
            t[r] = out[r * q + k] * c->tw[e];
        }
        for (int s = 0; s < p; s++) {
            cplx acc = 0;
            for (int r = 0; r < p; r++) {
                const int e = ((r * s) % p) * (c->m / p);
                acc += t[r] * c->tw[e];
            }
            out[s * q + k] = acc;
        }
    }
}

static void imdct_full(AVTXContext *c, void *_out, void *_in, ptrdiff_t stride)
{
    float *out = _out;
    const float *in = _in;
    const int N = c->n, M = c->m;
    const ptrdiff_t st = stride / (ptrdiff_t)sizeof(float);

    /* DCT-IV: u[n] = sum_k X[k] cos(pi/N (n + 1/2)(k + 1/2)) */
    for (int k = 0; k < M; k++)
        c->buf[k] = ((double)in[(2 * k) * st] + I * (double)in[(N - 1 - 2 * k) * st]) * c->pre[k];
    fft_rec(c, c->tmp, c->buf, M, 1, 0);
    for (int p = 0; p < M; p++) {
        cplx w = c->tmp[p] * c->post[p];
        c->u[2 * p] = creal(w);
        c->u[N - 1 - 2 * p] = -cimag(w);
    }
    /* unfold into the 2N-sample IMDCT and apply -scale */
    const double g = -c->scale;
    const int h = N / 2;
    for (int n = 0; n < h; n++)
        out[n] = (float)(g * c->u[n + h]);
    for (int n = h; n < 3 * h; n++)
        out[n] = (float)(-g * c->u[3 * h - 1 - n]);
    for (int n = 3 * h; n < 2 * N; n++)
        out[n] = (float)(-g * c->u[n - 3 * h]);
}

int av_tx_init(AVTXContext **ctx, av_tx_fn *tx, enum AVTXType type, int inv, int len, const void *scale,
               uint64_t flags)
{
    *ctx = NULL;
    if (type != AV_TX_FLOAT_MDCT || !inv || !(flags & AV_TX_FULL_IMDCT) || len < 4 || (len & 1))
        return AVERROR(EINVAL);
    AVTXContext *c = calloc(1, sizeof(*c));
    if (!c)
        return AVERROR(ENOMEM);
    c->n = len;
    c->m = len / 2;
    c->scale = *(const float *)scale;
    /* factor the FFT length */
    int m = c->m, nf = 0;
    c->factors = calloc(32, sizeof(int));
    while (m > 1 && nf < 31) {
        int f = (m % 4 == 0) ? 4 : (m % 2 == 0) ? 2 : (m % 3 == 0) ? 3 : (m % 5 == 0) ? 5 : 0;
        if (!f) {
            free(c->factors);
            free(c);
            return AVERROR(EINVAL);
        }
        c->factors[nf++] = f;
        m /= f;
    }
    c->nfactors = nf;
    c->tw = malloc(sizeof(cplx) * (size_t)c->m);
    c->pre = malloc(sizeof(cplx) * (size_t)c->m);
    c->post = malloc(sizeof(cplx) * (size_t)c->m);
    c->buf = malloc(sizeof(cplx) * (size_t)c->m);
    c->tmp = malloc(sizeof(cplx) * (size_t)c->m);
    c->u = malloc(sizeof(double) * (size_t)c->n);
    if (!c->factors || !c->tw || !c->pre || !c->post || !c->buf || !c->tmp || !c->u) {
        AVTXContext *t = c;
        av_tx_uninit(&t);
        return AVERROR(ENOMEM);
    }
    for (int k = 0; k < c->m; k++) {
        c->tw[k] = cexp(-2.0 * I * M_PI * k / c->m);
        c->pre[k] = cexp(-I * M_PI * k / c->n);
        c->post[k] = cexp(-I * M_PI * (4.0 * k + 1) / (4.0 * c->n));
    }
    *ctx = c;
    *tx = imdct_full;
    return 0;
}

void av_tx_uninit(AVTXContext **ctx)
{
    if (!ctx || !*ctx)
        return;
    AVTXContext *c = *ctx;
    free(c->factors);
    free(c->tw);
    free(c->pre);
    free(c->post);
    free(c->buf);
    free(c->tmp);
    free(c->u);
    free(c);
    *ctx = NULL;
}
