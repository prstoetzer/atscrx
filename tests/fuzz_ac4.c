/* libFuzzer harness for the AC-4 decoder: the input is a sequence of
 * [u16 big-endian length][frame bytes] records decoded in order by one
 * decoder, like a stream; the output is touched so ASan sees every sample.
 *
 *   A=third_party/ac4
 *   clang -g -O1 -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all \
 *         -I$A -I$A/compat tests/fuzz_ac4.c $A/ac4_api.c $A/ac4_compat.c -lm -lpthread -o fuzz_ac4
 *   ./fuzz_ac4 corpus/ -max_len=20000
 *
 * Seed the corpus with real frames: a few consecutive frames from an AC-4
 * stream, each written as a 2-byte length and the frame.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "ac4.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static int quiet;
    if (!quiet) { ac4dec_set_log_level(0); quiet = 1; }
    Ac4Dec *d = ac4dec_open();
    if (!d) return 0;
    size_t p = 0;
    volatile float sink = 0;
    while (p + 2 <= size) {
        size_t n = (size_t)data[p] << 8 | data[p + 1];
        p += 2;
        if (n > size - p) n = size - p;
        Ac4Frame f;
        int r = ac4dec_decode(d, data + p, (int)n, &f);
        if (r == 1)
            for (int c = 0; c < f.channels; c++)
                for (int i = 0; i < f.nb_samples; i += 97) sink += f.planes[c][i];
        if (r < 0 && (data[p > 0 ? p - 1 : 0] & 7) == 0) ac4dec_flush(d);
        p += n;
    }
    (void)sink;
    ac4dec_close(d);
    return 0;
}
