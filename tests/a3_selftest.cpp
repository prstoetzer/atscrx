// SPDX-License-Identifier: GPL-3.0-or-later
// Self tests for the ATSC 3.0 building blocks.
#include "atsc3_bootstrap.h"
#include "atsc3_fec.h"
#include "atsc3_l1.h"
#include "atsc3_ldpc.h"
#include "atsc3_phy.h"
#include "atsc3_tables_gen.h"

#include <random>

using namespace atscrx;
using namespace atscrx::a3;

static int fails = 0;
#define CHECK(c, ...)                         \
    do {                                      \
        if (!(c)) {                           \
            fails++;                          \
            fprintf(stderr, "FAIL: " __VA_ARGS__); \
            fprintf(stderr, "\n");            \
        }                                     \
    } while (0)

static void test_layouts() {
    int checked = 0;
    const int32_t (*dtab[3])[5] = {tbl::ref_data_cells_table_8K, tbl::ref_data_cells_table_16K,
                                    tbl::ref_data_cells_table_32K};
    const int32_t (*stab[3])[5] = {tbl::ref_sbs_cells_table_8K, tbl::ref_sbs_cells_table_16K,
                                    tbl::ref_sbs_cells_table_32K};
    for (int fft = 0; fft < 3; fft++)
        for (int pat = 0; pat < 16; pat++) {
            if (fft == 2 && (pat & 1)) continue;  // 32K supports Dy=2 only
            // SP24_x is not allowed with 8K FFT (A/322 Table 8.3); gr-atsc3's
            // reference table has (different) counts for these unused combinations
            if (fft == 0 && (pat == 12 || pat == 13)) continue;
            for (int cred = 0; cred < 5; cred++) {
                int ref = dtab[fft][pat][cred];
                if (ref == 0) continue;
                for (int l = 0; l < sp_dy(pat); l++) {
                    SymbolLayout L = make_layout(fft, cred, SK_DATA, 3, 0, pat, 0, l, 0);
                    CHECK((int)L.data.size() == ref, "data cells fft%d pat%d cred%d l%d: %zu vs %d", fft, pat,
                          cred, l, L.data.size(), ref);
                    checked++;
                }
                SymbolLayout S = make_layout(fft, cred, SK_SBS, 3, 0, pat, 0, 0, 0);
                CHECK((int)S.data.size() == stab[fft][pat][cred], "sbs cells fft%d pat%d cred%d: %zu vs %d",
                      fft, pat, cred, S.data.size(), stab[fft][pat][cred]);
                checked++;
            }
        }
    // preamble: every preamble structure
    for (int ps = 0; ps < 160; ps++) {
        PreambleStructure p = preamble_structure(ps);
        if (!p.valid) continue;
        for (int cred = 0; cred < 5; cred++) {
            SymbolLayout L = make_layout(p.fft_code, cred, SK_PREAMBLE, p.dx, p.power_idx, 0, 0, 0, 0);
            int ref = tbl::ref_preamble_cells_table[p.power_idx][cred];
            CHECK((int)L.data.size() == ref, "preamble cells ps%d cred%d: %zu vs %d", ps, cred, L.data.size(),
                  ref);
            checked++;
        }
        SymbolLayout F = make_layout(p.fft_code, 0, SK_FIRST_PREAMBLE, p.dx, p.power_idx, 0, 0, 0, 0);
        CHECK((int)F.data.size() == tbl::ref_preamble_cells_table[p.power_idx][4], "first preamble ps%d", ps);
    }
    printf("layouts: %d cell counts checked\n", checked);
}

static void test_freq_interleaver() {
    // must be a permutation
    for (int fft = 0; fft < 3; fft++) {
        SymbolLayout L = make_layout(fft, 0, SK_DATA, 3, 0, 6, 0, 0, 0);
        for (int s = 0; s < 4; s++) {
            std::vector<int> H;
            freq_interleaver(fft, (int)L.data.size(), s, H);
            std::vector<char> seen(L.data.size(), 0);
            bool ok = H.size() == L.data.size();
            for (int v : H)
                if (v < 0 || v >= (int)seen.size() || seen[v]++) ok = false;
            CHECK(ok, "freq interleaver fft%d sym%d not a permutation", fft, s);
        }
    }
    printf("frequency interleaver: ok\n");
}

static void test_ldpc() {
    std::mt19937 rng(1);
    for (int normal = 0; normal < 2; normal++)
        for (int cod = 0; cod < 12; cod++) {
            const LdpcCode& c = ldpc_code(normal, cod);
            std::vector<uint8_t> info(c.K), cw(c.N), nat(c.N);
            for (auto& b : info) b = rng() & 1;
            ldpc_encode(c, info.data(), cw.data());
            for (int i = 0; i < c.N; i++) nat[c.qc_to_nat[i]] = cw[i];
            int bad = 0;
            for (int ch = 0; ch < c.M; ch++) {
                int p = 0;
                for (int e = c.row_ptr[ch]; e < c.row_ptr[ch + 1]; e++) p ^= nat[c.col[e]];
                bad += p;
            }
            CHECK(bad == 0, "LDPC %s %s: %d parity checks fail", normal ? "64K" : "16K", rate_name(cod), bad);
            // noisy decode (BPSK at moderate SNR)
            LdpcDecoder dec(c);
            // Box-Muller on the raw generator: the same noise with libstdc++ and
            // libc++ (std::normal_distribution differs between them)
            auto gauss = [&rng]() {
                const double u1 = ((double)rng() + 1.0) / 4294967297.0, u2 = (double)rng() / 4294967296.0;
                return (float)(std::sqrt(-2.0 * std::log(u1)) * std::cos(6.283185307179586 * u2));
            };
            float sigma = 0.7f * std::sqrt(0.5f / ((cod + 2) / 15.0f));  // ~1 dB above BPSK capacity-ish
            std::vector<float> llr(c.N);
            for (int i = 0; i < c.N; i++) {
                float x = nat[i] ? -1.f : 1.f;
                float y = x + sigma * gauss();
                llr[i] = 2 * y / (sigma * sigma);
            }
            const float* lp[1] = {llr.data()};
            std::vector<uint8_t> out(c.N);
            uint8_t* op[1] = {out.data()};
            bool ok[1];
            double t0 = now_seconds();
            int it = dec.decode(lp, 1, 50, op, ok);
            double dt = now_seconds() - t0;
            int errs = 0;
            for (int i = 0; i < c.N; i++) errs += out[i] != nat[i];
            CHECK(ok[0] && errs == 0, "LDPC decode %s %s: ok=%d errs=%d", normal ? "64K" : "16K", rate_name(cod),
                  ok[0], errs);
            printf("ldpc %s %-5s edges %7zu maxdeg %2d: %2d it, %5.1f ms%s\n", normal ? "64K" : "16K",
                   rate_name(cod), c.col.size(), c.max_row_deg, it, dt * 1e3, bad ? "  ** H MISMATCH **" : "");
        }
}

static void test_bch() {
    std::mt19937 rng(7);
    for (int normal = 0; normal < 2; normal++) {
        Bch b(normal);
        int k = normal ? 38688 : 9552;
        std::vector<uint8_t> cw(k + b.parity_bits());
        for (int i = 0; i < k; i++) cw[i] = rng() & 1;
        b.encode(cw.data(), k, cw.data() + k);
        auto ref = cw;
        CHECK(b.decode(cw.data(), (int)cw.size()) == 0, "BCH clean decode");
        for (int e = 0; e < 12; e++) cw[rng() % cw.size()] ^= 1;
        int r = b.decode(cw.data(), (int)cw.size());
        CHECK(r > 0 && cw == ref, "BCH correct 12 errors (%d)", r);
        for (int e = 0; e < 20; e++) cw[rng() % cw.size()] ^= 1;
        r = b.decode(cw.data(), (int)cw.size());
        CHECK(r < 0 || cw != ref, "BCH 20 errors should fail");
        printf("bch %s: parity %d ok\n", normal ? "64K" : "16K", b.parity_bits());
    }
}

static void test_l1params() {
    for (int m = 1; m <= 5; m++) {
        L1FecParams p = l1_fec_params(false, m, 200);
        printf("L1B mode %d: cells %d (numbits %d, punc %d, rep %d)\n", m, p.cells, p.numbits, p.npunc, p.nrepeat);
    }
}

static void add_noise(std::vector<cf32>& c, float snr_db, std::mt19937& rng) {
    std::normal_distribution<float> g(0, 1);
    float s = std::sqrt(0.5f * std::pow(10.f, -snr_db / 10.f));
    for (auto& x : c) x += cf32(s * g(rng), s * g(rng));
}

static void test_l1() {
    std::mt19937 rng(3);
    L1Basic b;
    b.flm = 1;
    b.num_subframes = 0;
    b.preamble_num_symbols = 1;
    b.l1d_size_bytes = 40;
    b.l1d_fec_type = 2;
    b.l1d_total_cells = 1234;
    b.sf_fft = 1;
    b.sf_gi = 5;
    b.sf_nsyms = 99;
    b.sf_sp = 6;
    b.sf_sbs_last = 1;
    auto bits = l1b_build(b);
    CHECK(bits.size() == 200, "L1B size %zu", bits.size());
    for (int mode = 1; mode <= 5; mode++) {
        std::vector<cf32> cells;
        l1_encode(bits.data(), 200, false, mode, cells);
        float snr = mode == 1 ? -2.f : mode == 2 ? 2.f : mode == 3 ? 5.f : mode == 4 ? 10.f : 15.f;
        add_noise(cells, snr, rng);
        std::vector<float> csi(cells.size(), 1.f);
        std::vector<uint8_t> out;
        bool ok = l1_decode(cells.data(), csi.data(), (int)cells.size(), 200, false, mode, out);
        L1Basic r;
        bool p = ok && l1b_parse(out.data(), r);
        CHECK(p && r.l1d_total_cells == 1234 && r.sf_nsyms == 99, "L1B mode %d decode (ok=%d parse=%d)", mode, ok, p);
        printf("L1B mode %d: %zu cells @ %.0f dB -> %s\n", mode, cells.size(), snr, p ? "ok" : "FAIL");
    }
    L1Detail d;
    d.subframes.resize(1);
    d.subframes[0].plps.resize(1);
    PlpInfo& pl = d.subframes[0].plps[0];
    pl.size = 123456;
    pl.fec_type = 1;
    pl.mod = 3;
    pl.cod = 7;
    pl.ti_mode = 1;
    pl.cti_depth = 3;
    pl.cti_start_row = 777;
    d.bsid = 0x1234;
    for (int mode = 1; mode <= 7; mode++) {
        int nb = l1d_min_bytes(d, b) + 5;
        auto db = l1d_build(d, b, nb);
        std::vector<cf32> cells;
        l1_encode(db.data(), (int)db.size(), true, mode, cells);
        float snr = getenv("L1SNR") ? atof(getenv("L1SNR")) : (mode <= 2 ? 0.f : mode == 3 ? 5.f : mode == 4 ? 11.f : mode == 5 ? 15.f : mode == 6 ? 21.f : 26.f);
        add_noise(cells, snr, rng);
        std::vector<float> csi(cells.size(), 1.f);
        std::vector<uint8_t> out;
        bool ok = l1_decode(cells.data(), csi.data(), (int)cells.size(), (int)db.size(), true, mode, out);
        L1Detail r;
        bool p = ok && l1d_parse(out.data(), (int)out.size(), b, r);
        bool same = p && r.subframes.size() == 1 && r.subframes[0].plps.size() == 1 &&
                    r.subframes[0].plps[0].size == 123456 && r.subframes[0].plps[0].cti_start_row == 777 &&
                    r.bsid == 0x1234;
        CHECK(same, "L1D mode %d decode (ok=%d parse=%d)", mode, ok, p);
        printf("L1D mode %d: %d bytes -> %zu cells @ %.0f dB -> %s\n", mode, nb, cells.size(), snr, same ? "ok" : "FAIL");
    }
}

static void test_plp_fec() {
    std::mt19937 rng(5);
    struct C {
        int ft, mod, cod;
        float snr;
    } cfgs[] = {{1, 3, 7, 20.f}, {0, 0, 2, 3.f}, {3, 2, 9, 19.f}, {5, 4, 10, 27.f}, {1, 5, 11, 35.f},
                {0, 1, 6, 10.f}, {2, 3, 4, 16.f}, {4, 2, 0, 2.f}, {1, 1, 5, 9.f}, {0, 3, 3, 13.f}};
    for (auto& c : cfgs) {
        PlpFec f;
        f.fec_type = c.ft;
        f.mod = c.mod;
        f.cod = c.cod;
        int kp = f.kpayload();
        std::vector<uint8_t> bbp(kp / 8);
        for (auto& v : bbp) v = rng() & 0xff;
        std::vector<cf32> cells;
        plp_encode(f, bbp.data(), cells);
        add_noise(cells, c.snr, rng);
        std::vector<float> csi(cells.size(), 1.f);
        PlpDecoder dec(f);
        const cf32* cp[1] = {cells.data()};
        const float* wp[1] = {csi.data()};
        FecResult r[1];
        double t0 = now_seconds();
        dec.decode(cp, wp, 1, 50, r);
        double dt = now_seconds() - t0;
        bool same = r[0].ok && r[0].bbp == bbp;
        CHECK(same, "PLP FEC ft%d %s %s: ok=%d", c.ft, mod_name(c.mod), rate_name(c.cod), r[0].ok);
        printf("PLP ft%d %-7s %-5s @%4.1f dB: %s (%d it, %.0f ms)\n", c.ft, mod_name(c.mod), rate_name(c.cod),
               c.snr, same ? "ok" : "FAIL", r[0].iterations, dt * 1e3);
    }
}

static void test_bootstrap() {
    std::mt19937 rng(11);
    const double fs = 6.912e6;
    BootstrapDetector det(fs);
    int good = 0, trials = 10;
    for (int t = 0; t < trials; t++) {
        int ps = rng() % 160, mttn = rng() % 32, ver = t % 2 ? 0 : (int)(rng() % 8);
        uint8_t sig[3];
        bootstrap_signal_bytes(0, mttn, 0, 2, ps, sig);
        std::vector<cf32> bs;
        bootstrap_generate_rate(ver, sig, fs, bs);
        // embed at a fractional position with CFO and noise
        double off = 20000 + (rng() % 1000) + 0.37;
        // up to +-9 kHz: exercises the integer (3 kHz) offset search
        double cfo = t < 4 ? ((int)(rng() % 2400) - 1200) : ((int)(rng() % 18000) - 9000);
        int n = 60000;
        std::vector<cf32> x(n, cf32(0, 0));
        std::normal_distribution<float> g(0, 1);
        for (int i = 0; i < n; i++) {
            double tt = i - off;  // nearest-sample placement plus fractional via linear interp
            int k = (int)std::floor(tt);
            double fr = tt - k;
            cf32 v(0, 0);
            if (k >= 0 && k + 1 < (int)bs.size()) v = bs[k] * (float)(1 - fr) + bs[k + 1] * (float)fr;
            double ph = kTwoPi * cfo * i / fs;
            x[i] = v * cf32((float)std::cos(ph), (float)std::sin(ph));
        }
        float ps_ = 0;
        for (auto& v : bs) ps_ += std::norm(v);
        ps_ /= bs.size();
        float ns = std::sqrt(ps_ * 0.5f * std::pow(10.f, -5.f / 10.f));  // 5 dB SNR
        for (auto& v : x) v += cf32(ns * g(rng), ns * g(rng));
        det.reset_scan();
        std::vector<int64_t> c;
        det.scan(x.data(), 0, 0, n - 16000, c);
        BootstrapInfo bi;
        bool ok = false;
        for (auto cn : c)
            if (det.decode(x.data(), 0, n, cn, bi)) { ok = true; break; }
        bool same = ok && bi.preamble_structure == ps && bi.min_time_to_next == mttn && bi.bsr == 2 &&
                    bi.minor_version == ver && std::fabs(bi.t0 - off) < 0.5 && std::fabs(bi.cfo_hz - cfo) < 30;
        if (same) good++;
        printf("bootstrap v%d ps %3d cfo %+5.0f: %s (t0 err %+.2f, cfo %+.0f, q %.2f, %zu cand)\n", ver, ps, cfo,
               same ? "ok" : "FAIL", ok ? bi.t0 - off : 0.0, ok ? bi.cfo_hz : 0.0, ok ? bi.quality : 0.0, c.size());
    }
    CHECK(good == trials, "bootstrap %d/%d", good, trials);
}

// fast symmetric demapper vs brute-force max-log
static void test_demapper() {
    std::mt19937 rng(7);
    std::normal_distribution<float> g(0.f, 0.6f);
    int checked = 0;
    double maxerr = 0;
    for (int mod = 0; mod <= 3; mod++)
        for (int cod = 0; cod < 12; cod++) {
            Demapper dm;
            dm.init(mod, cod);
            const std::vector<cf32>& P = dm.points();
            const int m = dm.bits(), M = (int)P.size();
            const int n = 203;
            std::vector<cf32> x(n);
            std::vector<float> w(n), llr((size_t)n * m);
            for (int i = 0; i < n; i++) {
                x[i] = P[rng() % M] + cf32(g(rng), g(rng)) * (i % 3 == 0 ? 1.f : 0.2f);
                w[i] = 0.5f + (rng() % 100) / 50.f;
            }
            dm.demap(x.data(), w.data(), n, llr.data());
            for (int i = 0; i < n; i++)
                for (int b = 0; b < m; b++) {
                    const int k = m - 1 - b;
                    float m0 = 1e30f, m1 = 1e30f;
                    for (int t = 0; t < M; t++) {
                        float d = std::norm(x[i] - P[t]);
                        if ((t >> k) & 1) m1 = std::min(m1, d);
                        else m0 = std::min(m0, d);
                    }
                    float r = w[i] * (m1 - m0);
                    double e = std::fabs(r - llr[(size_t)i * m + b]) / (1.0 + std::fabs(r));
                    maxerr = std::max(maxerr, e);
                    checked++;
                }
        }
    printf("demapper: %d LLRs vs brute force, max rel. error %.2g\n", checked, maxerr);
    CHECK(maxerr < 1e-4, "demapper mismatch %.3g", maxerr);
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "dm") {
        test_demapper();
        return fails ? 1 : 0;
    }
    if (argc > 1 && std::string(argv[1]) == "bs") {
        test_bootstrap();
        return fails ? 1 : 0;
    }
    if (argc > 1 && std::string(argv[1]) == "fec") {
        test_l1();
        test_plp_fec();
        printf(fails ? "\n%d FAILURES\n" : "\nall tests passed\n", fails);
        return fails ? 1 : 0;
    }
    test_layouts();
    test_freq_interleaver();
    test_bch();
    test_l1params();
    test_demapper();
    test_ldpc();
    test_l1();
    test_plp_fec();
    test_bootstrap();
    printf(fails ? "\n%d FAILURES\n" : "\nall tests passed\n", fails);
    return fails ? 1 : 0;
}
