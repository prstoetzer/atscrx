/*
 * The public API (ac4.h) around Librempeg's AC-4 decoder, compiled in the
 * same translation unit because its entry points are static.
 *
 * Copyright (c) 2026 atscrx contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <setjmp.h>

#define AC4_STANDALONE 1
#include "ac4dec.c"

#include "ac4.h"

extern int ac4_log_level;

/* a failed internal check abandons the frame being decoded */
static _Thread_local jmp_buf *ac4_jmp;
static _Thread_local char ac4_assert_msg[160];

void ac4_assert_fail(const char *expr, const char *file, int line)
{
    snprintf(ac4_assert_msg, sizeof(ac4_assert_msg), "internal check failed: %s (%s:%d)", expr, file, line);
    if (ac4_jmp)
        longjmp(*ac4_jmp, 1);
    fprintf(stderr, "[ac4] %s\n", ac4_assert_msg);
    abort();
}

struct Ac4Dec {
    AVCodecContext avctx;
    AC4DecodeContext *priv;
    AVFrame frame;
    float *planes[16];
    uint8_t *ext[16];
    int plane_cap;  /* samples allocated per plane */
    int failed;
    char err[192];
};

int ff_get_buffer(AVCodecContext *avctx, AVFrame *frame, int flags)
{
    (void)flags;
    Ac4Dec *d = avctx->opaque;
    const int ch = avctx->ch_layout.nb_channels;
    if (ch <= 0 || ch > 16 || frame->nb_samples <= 0)
        return AVERROR_INVALIDDATA;
    if (frame->nb_samples > d->plane_cap) {
        for (int i = 0; i < 16; i++) {
            free(d->planes[i]);
            d->planes[i] = NULL;
        }
        d->plane_cap = 0;
        for (int i = 0; i < 16; i++) {
            d->planes[i] = calloc((size_t)frame->nb_samples, sizeof(float));
            if (!d->planes[i])
                return AVERROR(ENOMEM);
        }
        d->plane_cap = frame->nb_samples;
    }
    for (int i = 0; i < 16; i++)
        d->ext[i] = (uint8_t *)d->planes[i];
    frame->extended_data = d->ext;
    return 0;
}

void ac4dec_set_log_level(int level)
{
    static const int map[] = {AV_LOG_QUIET, AV_LOG_ERROR, AV_LOG_WARNING, AV_LOG_DEBUG};
    ac4_log_level = map[level < 0 ? 0 : level > 3 ? 3 : level];
}

Ac4Dec *ac4dec_open(void)
{
    Ac4Dec *d = calloc(1, sizeof(*d));
    if (!d)
        return NULL;
    d->priv = calloc(1, sizeof(AC4DecodeContext));
    if (!d->priv) {
        free(d);
        return NULL;
    }
    d->avctx.priv_data = d->priv;
    d->avctx.opaque = d;
    jmp_buf jb;
    jmp_buf *saved = ac4_jmp;
    ac4_jmp = &jb;
    int ret;
    if (setjmp(jb))
        ret = AVERROR_BUG;
    else
        ret = ac4_decode_init(&d->avctx);
    ac4_jmp = saved;
    if (ret < 0) {
        ac4dec_close(d);
        return NULL;
    }
    return d;
}

void ac4dec_close(Ac4Dec *d)
{
    if (!d)
        return;
    if (d->priv)
        ac4_decode_end(&d->avctx);
    free(d->priv);
    for (int i = 0; i < 16; i++)
        free(d->planes[i]);
    free(d);
}

void ac4dec_flush(Ac4Dec *d)
{
    if (d)
        ac4_flush(&d->avctx);
}

const char *ac4dec_last_error(const Ac4Dec *d) { return d ? d->err : ""; }

int ac4dec_decode(Ac4Dec *d, const uint8_t *data, int size, Ac4Frame *out)
{
    AVPacket pkt = {data, size};
    int got = 0, ret;
    jmp_buf jb;
    jmp_buf *saved = ac4_jmp;

    memset(out, 0, sizeof(*out));
    d->err[0] = 0;
    memset(&d->frame, 0, sizeof(d->frame));
    ac4_jmp = &jb;
    if (setjmp(jb)) {
        ac4_jmp = saved;
        snprintf(d->err, sizeof(d->err), "%s", ac4_assert_msg);
        ac4_flush(&d->avctx);
        return AVERROR_INVALIDDATA;
    }
    ret = ac4_decode_frame(&d->avctx, &d->frame, &got, &pkt);
    ac4_jmp = saved;
    if (ret < 0) {
        snprintf(d->err, sizeof(d->err), "%s",
                 ret == AVERROR_PATCHWELCOME ? "unsupported AC-4 feature (object audio?)" : "invalid AC-4 frame");
        return ret;
    }
    if (!got)
        return 0;
    out->planes = (const float *const *)d->planes;
    out->nb_samples = d->frame.nb_samples;
    out->channels = d->avctx.ch_layout.nb_channels;
    out->sample_rate = d->avctx.sample_rate;
    {
        /* the core runs at 44.1 / 48 kHz times the video-locking ratio */
        const double base = d->priv->fs_index ? 48000.0 : 44100.0;
        const AVRational r = d->priv->resampling_ratio;
        out->exact_rate = r.num > 0 ? base * r.den / r.num : base;
    }
    out->channel_mask = d->avctx.ch_layout.u.mask;
    out->key = !!(d->frame.flags & AV_FRAME_FLAG_KEY);
    return 1;
}
