/*
 * AC-4 audio decoding (ETSI TS 103 190), as used by ATSC 3.0 (A/342).
 *
 * The decoder is Librempeg's (libavcodec/ac4dec.c by Paul B Mahol), built
 * here without libavcodec. Channel-based presentations decode (mono to
 * 7.1.4 beds, A-SPX, A-CPL, stereo and 5.x processing); object-based
 * (A-JOC / immersive object) presentations are not supported by it.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef ATSCRX_AC4_H
#define ATSCRX_AC4_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Ac4Dec Ac4Dec;

Ac4Dec *ac4dec_open(void);
void ac4dec_close(Ac4Dec *d);
/* forget the stream state (after a discontinuity); decoding resumes at the next I-frame */
void ac4dec_flush(Ac4Dec *d);
/* stderr logging of the decoder: 0 quiet, 1 errors, 2 warnings, 3 debug */
void ac4dec_set_log_level(int level);

typedef struct Ac4Frame {
    const float *const *planes; /* one array per channel, nb_samples long; valid until the next call */
    int nb_samples;
    int channels;
    int sample_rate;            /* nominal rate of the samples (46034 Hz for 29.97 fps video-locked frames) */
    double exact_rate;          /* the same, unrounded */
    uint64_t channel_mask;      /* FFmpeg AV_CH_* bits, in plane order */
    int key;                    /* an I-frame */
} Ac4Frame;

/*
 * Decode one frame: a raw_ac4_frame as stored in MP4 / DASH samples, or an
 * ac4_syncframe (0xAC40 / 0xAC41 header) as carried in MPEG-TS.
 * Returns 1 with *out filled, 0 when there is nothing to output yet (waiting
 * for an I-frame), or a negative error; after an error the decoder waits for
 * the next I-frame.
 */
int ac4dec_decode(Ac4Dec *d, const uint8_t *data, int size, Ac4Frame *out);

/* a short description of the last error */
const char *ac4dec_last_error(const Ac4Dec *d);

#ifdef __cplusplus
}
#endif

#endif
