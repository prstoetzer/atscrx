#include "flacenc.h"

#include <algorithm>
#include <climits>
#include <cstdlib>

namespace atscrx {

namespace {

class BitWriter {
public:
    void put(uint64_t v, int n) {  // n <= 57
        for (int i = n - 1; i >= 0; i--) bit((v >> i) & 1);
    }
    void bit(unsigned b) {
        cur_ = (uint8_t)(cur_ << 1 | (b & 1));
        if (++n_ == 8) {
            buf.push_back(cur_);
            cur_ = 0;
            n_ = 0;
        }
    }
    void zeros(uint64_t count) {
        for (uint64_t i = 0; i < count; i++) bit(0);
    }
    void align() {
        while (n_) bit(0);
    }
    std::vector<uint8_t> buf;

private:
    uint8_t cur_ = 0;
    int n_ = 0;
};

uint8_t crc8(const uint8_t* p, size_t n) {
    uint8_t c = 0;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int b = 0; b < 8; b++) c = (uint8_t)(c & 0x80 ? (c << 1) ^ 0x07 : c << 1);
    }
    return c;
}

uint16_t crc16(const uint8_t* p, size_t n) {
    uint16_t c = 0;
    for (size_t i = 0; i < n; i++) {
        c ^= (uint16_t)(p[i] << 8);
        for (int b = 0; b < 8; b++) c = (uint16_t)(c & 0x8000 ? (c << 1) ^ 0x8005 : c << 1);
    }
    return c;
}

// FLAC's UTF-8-like coding of the frame / sample number (up to 36 bits)
void put_coded_number(BitWriter& w, uint64_t v) {
    if (v < 0x80) {
        w.put(v, 8);
        return;
    }
    int bytes = v < 0x800 ? 2 : v < 0x10000 ? 3 : v < 0x200000 ? 4 : v < 0x4000000 ? 5 : v < 0x80000000ull ? 6 : 7;
    const int first_bits = bytes == 7 ? 0 : 7 - bytes;
    const uint64_t lead = bytes == 7 ? 0xFE : (0xFF00 >> bytes) & 0xFF;
    w.put(lead | (v >> (6 * (bytes - 1))), 8);
    (void)first_bits;
    for (int i = bytes - 2; i >= 0; i--) w.put(0x80 | ((v >> (6 * i)) & 0x3F), 8);
}

inline uint32_t zigzag(int32_t v) { return v >= 0 ? (uint32_t)v << 1 : ((uint32_t)(-(int64_t)v) << 1) - 1; }

// bits for n Rice-coded values with parameter k
uint64_t rice_bits(const uint32_t* u, int n, int k) {
    uint64_t b = (uint64_t)n * (k + 1);
    for (int i = 0; i < n; i++) b += u[i] >> k;
    return b;
}

struct Partitioning {
    int order = 0;
    std::vector<int> params;
    uint64_t bits = ~0ull;
};

Partitioning best_partitioning(const uint32_t* u, int n_block, int pred_order, int max_param) {
    Partitioning best;
    for (int po = 0; po <= 6; po++) {
        if (n_block % (1 << po)) break;
        const int psize = n_block >> po;
        if (psize <= pred_order) break;
        Partitioning p;
        p.order = po;
        p.bits = 0;
        int start = 0;
        for (int part = 0; part < (1 << po); part++) {
            const int cnt = part == 0 ? psize - pred_order : psize;
            const uint32_t* v = u + start;
            uint64_t sum = 0;
            for (int i = 0; i < cnt; i++) sum += v[i];
            int k = 0;
            const uint64_t mean = cnt ? sum / (uint64_t)cnt : 0;
            while (k < max_param && (1ull << (k + 1)) <= mean + 1) k++;
            uint64_t bk = rice_bits(v, cnt, k);
            for (int kk : {k - 1, k + 1})
                if (kk >= 0 && kk <= max_param) {
                    uint64_t b2 = rice_bits(v, cnt, kk);
                    if (b2 < bk) bk = b2, k = kk;
                }
            p.params.push_back(k);
            p.bits += bk + (max_param > 14 ? 5 : 4);
            start += cnt;
        }
        if (p.bits < best.bits) best = p;
    }
    return best;
}

}  // namespace

FlacEncoder::FlacEncoder(int channels, int sample_rate, int bits) : ch_(channels), rate_(sample_rate), bits_(bits) {}

std::vector<uint8_t> FlacEncoder::header() const {
    BitWriter w;
    w.put(0x664C6143, 32);  // "fLaC"
    w.put(0x80, 8);         // last metadata block, STREAMINFO
    w.put(34, 24);
    w.put(16, 16);          // min / max block size: variable
    w.put(65535, 16);
    w.put(0, 24);           // min / max frame size unknown
    w.put(0, 24);
    w.put((uint32_t)rate_, 20);
    w.put((uint32_t)(ch_ - 1), 3);
    w.put((uint32_t)(bits_ - 1), 5);
    w.put(0, 36);           // total samples unknown
    for (int i = 0; i < 4; i++) w.put(0, 32);  // MD5 unknown
    return w.buf;
}

std::vector<uint8_t> FlacEncoder::encode(const int32_t* const* planes, int n, uint64_t first_sample) {
    BitWriter w;
    // ---- frame header (variable block size: coded sample number)
    w.put(0x3FFE, 14);
    w.put(0, 1);
    w.put(1, 1);
    w.put(0x7, 4);  // 16-bit (block size - 1) at the end of the header
    int rate_code;
    switch (rate_) {
        case 44100: rate_code = 0x9; break;
        case 48000: rate_code = 0xA; break;
        case 96000: rate_code = 0xB; break;
        default: rate_code = rate_ <= 65535 ? 0xD : 0x0;  // 16-bit Hz, or from STREAMINFO
    }
    w.put((uint32_t)rate_code, 4);
    w.put((uint32_t)(ch_ - 1), 4);  // independent channels
    w.put(bits_ == 16 ? 0x4 : bits_ == 24 ? 0x6 : bits_ == 8 ? 0x1 : 0x0, 3);
    w.put(0, 1);
    put_coded_number(w, first_sample);
    w.put((uint32_t)(n - 1), 16);
    if (rate_code == 0xD) w.put((uint32_t)rate_, 16);
    w.align();
    w.put(crc8(w.buf.data(), w.buf.size()), 8);

    // ---- one subframe per channel
    const int max_param = bits_ > 16 ? 30 : 14;
    std::vector<int32_t> res((size_t)n);
    std::vector<uint32_t> u((size_t)n);
    for (int c = 0; c < ch_; c++) {
        const int32_t* x = planes[c];
        bool constant = true;
        for (int i = 1; i < n && constant; i++) constant = x[i] == x[0];
        w.put(0, 1);
        if (constant) {
            w.put(0x00, 6);
            w.put(0, 1);
            w.put((uint32_t)x[0] & ((1u << bits_) - 1), bits_);
            continue;
        }
        // pick the fixed predictor with the smallest residual
        int best_order = 0;
        uint64_t best_sum = ~0ull;
        for (int order = 0; order <= 4 && order < n; order++) {
            uint64_t sum = 0;
            for (int i = order; i < n; i++) {
                int64_t e;
                switch (order) {
                    case 0: e = x[i]; break;
                    case 1: e = (int64_t)x[i] - x[i - 1]; break;
                    case 2: e = (int64_t)x[i] - 2LL * x[i - 1] + x[i - 2]; break;
                    case 3: e = (int64_t)x[i] - 3LL * x[i - 1] + 3LL * x[i - 2] - x[i - 3]; break;
                    default: e = (int64_t)x[i] - 4LL * x[i - 1] + 6LL * x[i - 2] - 4LL * x[i - 3] + x[i - 4];
                }
                sum += (uint64_t)(e < 0 ? -e : e);
            }
            if (sum < best_sum) best_sum = sum, best_order = order;
        }
        const int o = best_order;
        for (int i = o; i < n; i++) {
            int64_t e;
            switch (o) {
                case 0: e = x[i]; break;
                case 1: e = (int64_t)x[i] - x[i - 1]; break;
                case 2: e = (int64_t)x[i] - 2LL * x[i - 1] + x[i - 2]; break;
                case 3: e = (int64_t)x[i] - 3LL * x[i - 1] + 3LL * x[i - 2] - x[i - 3]; break;
                default: e = (int64_t)x[i] - 4LL * x[i - 1] + 6LL * x[i - 2] - 4LL * x[i - 3] + x[i - 4];
            }
            res[(size_t)(i - o)] = (int32_t)e;
            u[(size_t)(i - o)] = zigzag((int32_t)e);
        }
        Partitioning p = best_partitioning(u.data(), n, o, max_param);
        const uint64_t verbatim_bits = (uint64_t)n * bits_;
        if (p.bits + (uint64_t)o * bits_ >= verbatim_bits || p.params.empty()) {
            w.put(0x01, 6);
            w.put(0, 1);
            for (int i = 0; i < n; i++) w.put((uint32_t)x[i] & ((1u << bits_) - 1), bits_);
            continue;
        }
        w.put((uint32_t)(0x08 | o), 6);
        w.put(0, 1);
        for (int i = 0; i < o; i++) w.put((uint32_t)x[i] & ((1u << bits_) - 1), bits_);
        const bool rice2 = max_param > 14;
        w.put(rice2 ? 1 : 0, 2);
        w.put((uint32_t)p.order, 4);
        const int psize = n >> p.order;
        int start = 0;
        for (int part = 0; part < (1 << p.order); part++) {
            const int k = p.params[(size_t)part];
            const int cnt = part == 0 ? psize - o : psize;
            w.put((uint32_t)k, rice2 ? 5 : 4);
            for (int i = 0; i < cnt; i++) {
                const uint32_t v = u[(size_t)(start + i)];
                w.zeros(v >> k);
                w.bit(1);
                if (k) w.put(v & ((1u << k) - 1), k);
            }
            start += cnt;
        }
    }
    w.align();
    const uint16_t crc = crc16(w.buf.data(), w.buf.size());
    w.put(crc, 16);
    min_block_ = std::min(min_block_, (uint32_t)n);
    max_block_ = std::max(max_block_, (uint32_t)n);
    return w.buf;
}

}  // namespace atscrx
