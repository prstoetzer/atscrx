// SPDX-License-Identifier: GPL-3.0-or-later
// atscrx - ATSC 1.0 / ATSC 3.0 receiver for the Airspy Mini (macOS, Linux)
#include "atsc1.h"
#include "atsc3.h"
#include "atsc3_alp.h"
#include "atsc3_mmt.h"
#include "atsc3_route.h"
#include "common.h"
#include "io.h"
#include "ts.h"

#include <getopt.h>
#include <signal.h>

#include <cstring>
#include <memory>
#include <string>

using namespace atscrx;

#ifndef ATSCRX_VERSION
#define ATSCRX_VERSION "0.5.0"
#endif
static const char* kVersion = ATSCRX_VERSION;

static void usage() {
    fprintf(stderr,
"atscrx %s - ATSC 1.0 (8-VSB) and ATSC 3.0 (OFDM) receiver for the Airspy Mini\n"
"\n"
"Usage: atscrx [options]\n"
"\n"
"Tuning / source:\n"
"  -c, --channel N         US RF channel (2-69); sets the center frequency\n"
"  -f, --freq HZ           center frequency in Hz (e.g. 593e6)\n"
"  -s, --standard S        atsc1 | atsc3 | auto (default auto)\n"
"  -r, --samplerate HZ     Airspy sample rate: 10e6 (default, Mini unofficial) or 6e6\n"
"  -g, --gain N            Airspy linearity gain preset 0-21 (default 16)\n"
"      --sensitivity N     Airspy sensitivity gain preset 0-21 (instead of -g)\n"
"      --lna N --mixer N --vga N   manual gains (0-14/0-15/0-15)\n"
"      --lna-agc --mixer-agc       enable tuner AGC stages\n"
"  -b, --bias-tee          enable 4.5 V bias tee (powers a mast amplifier)\n"
"      --serial HEX        open the Airspy with this serial number\n"
"  -i, --input FILE        read IQ samples from FILE ('-' = stdin) instead of Airspy\n"
"      --format F          cf32 | cs16 | cs8 | cu8 (default cs16)\n"
"      --rate HZ           sample rate of the input file (default 10e6)\n"
"      --record FILE       also record the raw IQ (cs16) to FILE\n"
"  -t, --duration SEC      stop after SEC seconds of samples\n"
"\n"
"Output:\n"
"  -o, --output DEST       transport stream output: FILE, '-' (stdout) or\n"
"                          udp://host:port (default: none)\n"
"                          ATSC 1.0: the full 19.39 Mb/s MPEG-2 TS.\n"
"                          ATSC 3.0: MPEG-2 TS carried in ALP (if any).\n"
"      --pcap FILE         ATSC 3.0: write all decoded IP packets to a pcap file\n"
"      --udp-out ADDR      ATSC 3.0: re-send each decoded UDP payload to ADDR\n"
"                          (e.g. 127.0.0.1) keeping the original port\n"
"                          ('mcast' = to the original multicast group)\n"
"      --plp LIST          ATSC 3.0: decode only these PLP ids (e.g. 0,1)\n"
"      --route-dir DIR     ATSC 3.0: write the services into DIR: ROUTE objects\n"
"                          (SLS fragments, MPD, DASH init/media segments) and\n"
"                          MMT assets (one fragmented MP4 file per asset)\n"
"      --ip-input FILE     ATSC 3.0: read the IP stream from a pcap file (as\n"
"                          written by --pcap, or captured on a network) instead\n"
"                          of RF; use with --route-dir and/or --udp-out\n"
"\n"
"ATSC 3.0 receiver:\n"
"      --threads N         LDPC worker threads (default: cores - 1)\n"
"      --ldpc-iter N       maximum LDPC iterations (default 30)\n"
"      --ce-alpha X        channel estimate time smoothing, 0.05-1 (default 0.3;\n"
"                          use 1 for fast-moving/mobile reception)\n"
"      --ce-linear         linear instead of Wiener frequency interpolation\n"
"\n"
"ATSC 1.0 equalizer:\n"
"      --ffe N --ffe-pre N --dfe N   tap counts (default 64 / 20 / 128)\n"
"      --eq-every N        adapt every Nth data symbol (saves CPU)\n"
"      --mu-train X --mu-dd X      normalized LMS steps (default 0.1 / 0.06)\n"
"      --pll-bw HZ         pilot PLL bandwidth (default 400)\n"
"\n"
"Misc:\n"
"  -v, --verbose           more logging (repeat for debug)\n"
"  -q, --quiet             only errors and the channel list\n"
"      --status SEC        status interval (default 1, 0 = off)\n"
"  -h, --help\n"
"\n"
"Examples:\n"
"  atscrx -c 27 -o - | vlc -                    # watch RF 27 (ATSC 1.0)\n"
"  atscrx -c 27 -o udp://127.0.0.1:1234        # then: vlc udp://@:1234\n"
"  atscrx -c 32 -s atsc3 --pcap ch32.pcap      # ATSC 3.0 IP stream to pcap\n"
"  atscrx -c 32 -s atsc3 --route-dir ch32/     # ATSC 3.0 DASH segments to files\n"
"  atscrx -i capture.cs16 --rate 10e6 -o out.ts\n"
"  atscrx --ip-input ch32.pcap --route-dir ch32/  # services of a pcap to files\n",
            kVersion);
}

static double channel_to_freq(int ch) {
    if (ch >= 2 && ch <= 4) return (54 + (ch - 2) * 6 + 3) * 1e6;
    if (ch >= 5 && ch <= 6) return (76 + (ch - 5) * 6 + 3) * 1e6;
    if (ch >= 7 && ch <= 13) return (174 + (ch - 7) * 6 + 3) * 1e6;
    if (ch >= 14 && ch <= 69) return (470 + (ch - 14) * 6 + 3) * 1e6;
    return 0;
}

static void on_signal(int) { g_stop = true; }

enum LongOpt {
    O_SENS = 1000, O_LNA, O_MIXER, O_VGA, O_LNAAGC, O_MIXAGC, O_SERIAL, O_FORMAT, O_RATE,
    O_RECORD, O_PCAP, O_PLLBW, O_MUT, O_MUD, O_UDPOUT, O_PLP, O_FFE, O_FFEPRE, O_DFE, O_EQEVERY, O_STATUS,
    O_LDPCIT, O_THREADS, O_CEALPHA, O_CELIN, O_ROUTE, O_IPIN
};

// --ip-input: the decoded IP stream of a pcap file (Ethernet, raw IPv4,
// BSD loopback, Linux cooked) through the same LLS / ROUTE / MMT handling as
// the RF path.
static int run_ip_input(const std::string& path, const std::string& route_dir, const std::string& udp_out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        LOGE("cannot open %s", path.c_str());
        return 1;
    }
    uint8_t gh[24];
    if (fread(gh, 1, 24, f) != 24) {
        LOGE("%s: not a pcap file", path.c_str());
        fclose(f);
        return 1;
    }
    uint32_t magic;
    memcpy(&magic, gh, 4);
    const bool swapped = magic == 0xd4c3b2a1u || magic == 0x4d3cb2a1u;
    if (magic != 0xa1b2c3d4u && magic != 0xa1b23c4du && !swapped) {
        LOGE("%s: not a pcap file (pcapng is not supported)", path.c_str());
        fclose(f);
        return 1;
    }
    auto u32 = [&](const uint8_t* p) {
        uint32_t v;
        memcpy(&v, p, 4);
        return swapped ? __builtin_bswap32(v) : v;
    };
    const uint32_t linktype = u32(gh + 20) & 0xffff;
    auto ip_offset = [&](const uint8_t* p, size_t n) -> long {
        switch (linktype) {
            case 101:
            case 228: return n >= 20 && (p[0] >> 4) == 4 ? 0 : -1;
            case 0: return n >= 24 && (p[4] >> 4) == 4 ? 4 : -1;
            case 1: {
                size_t o = 12;
                while (o + 2 <= n && (((p[o] << 8) | p[o + 1]) == 0x8100 || ((p[o] << 8) | p[o + 1]) == 0x88a8)) o += 4;
                return o + 2 <= n && ((p[o] << 8) | p[o + 1]) == 0x0800 ? (long)(o + 2) : -1;
            }
            case 113: return n >= 36 && ((p[14] << 8) | p[15]) == 0x0800 ? 16 : -1;
            case 276: return n >= 40 && ((p[0] << 8) | p[1]) == 0x0800 ? 20 : -1;
            default: return -1;
        }
    };
    a3::IpHandler iph(udp_out);
    iph.on_report = [](const std::string& r) {
        fprintf(stderr, "ATSC 3.0 services (SLT):\n%s", r.c_str());
        fflush(stderr);
    };
    std::unique_ptr<a3::RouteExtractor> route;
    std::unique_ptr<a3::MmtReceiver> mmt;
    if (!route_dir.empty()) {
        route = std::make_unique<a3::RouteExtractor>(route_dir);
        mmt = std::make_unique<a3::MmtReceiver>(route_dir);
        iph.on_slt = [&](const std::map<int, a3::Service>& s) {
            route->set_services(s);
            mmt->set_services(s);
        };
        iph.on_udp = [&](uint32_t ip, int port, const uint8_t* p, size_t n) {
            route->udp(ip, port, p, n);
            mmt->udp(ip, port, p, n);
        };
    }
    std::vector<uint8_t> pkt(262144);
    uint64_t records = 0, ip_packets = 0;
    while (!g_stop) {
        uint8_t rh[16];
        uint32_t incl = 0;
        if (fread(rh, 1, 16, f) != 16 || (incl = u32(rh + 8)) > pkt.size() || fread(pkt.data(), 1, incl, f) != incl)
            break;
        records++;
        const long off = ip_offset(pkt.data(), incl);
        if (off < 0) continue;
        ip_packets++;
        iph.handle(pkt.data() + off, incl - (size_t)off, 0);
    }
    fclose(f);
    if (mmt) mmt->flush();
    LOGI("%s: %llu records, %llu IPv4 packets", path.c_str(), (unsigned long long)records,
         (unsigned long long)ip_packets);
    if (route)
        LOGI("ROUTE: %llu objects written (%llu bytes)", (unsigned long long)route->objects_written(),
             (unsigned long long)route->bytes_written());
    if (mmt) {
        const a3::MmtStats ms = mmt->stats();
        if (ms.packets) {
            LOGI("MMT: %llu packets, %llu signalling messages, %llu fragments", (unsigned long long)ms.packets,
                 (unsigned long long)ms.messages, (unsigned long long)ms.fragments);
            for (const a3::MmtAsset& a : mmt->assets())
                LOGI("MMT: service %d packet_id %d %s %s%s%s: %llu MPUs (%llu complete, %llu partial, %llu "
                     "dropped), %llu packets lost",
                     a.service, a.packet_id, a.kind.empty() ? "?" : a.kind.c_str(),
                     a.codec.empty() ? a.type.c_str() : a.codec.c_str(), a.lang.empty() ? "" : " ",
                     a.lang.c_str(), (unsigned long long)a.mpus, (unsigned long long)a.complete,
                     (unsigned long long)a.partial, (unsigned long long)a.dropped, (unsigned long long)a.lost);
        }
    }
    return 0;
}

int main(int argc, char** argv) {
    std::string standard = "auto", input, output, pcap, udp_out, record, plp_list, route_dir, ip_input;
    int ldpc_iter = 30, threads = 0;
    float ce_alpha = 0.3f;
    bool ce_linear = false;
    SampleFormat fmt = SampleFormat::CS16;
    double file_rate = 10e6, duration = 0, status_every = 1.0;
    AirspyConfig acfg;
    Atsc1Options a1;
    int channel = 0;

    static const option lopts[] = {
        {"channel", required_argument, 0, 'c'}, {"freq", required_argument, 0, 'f'},
        {"standard", required_argument, 0, 's'}, {"samplerate", required_argument, 0, 'r'},
        {"gain", required_argument, 0, 'g'}, {"sensitivity", required_argument, 0, O_SENS},
        {"lna", required_argument, 0, O_LNA}, {"mixer", required_argument, 0, O_MIXER},
        {"vga", required_argument, 0, O_VGA}, {"lna-agc", no_argument, 0, O_LNAAGC},
        {"mixer-agc", no_argument, 0, O_MIXAGC}, {"bias-tee", no_argument, 0, 'b'},
        {"serial", required_argument, 0, O_SERIAL}, {"input", required_argument, 0, 'i'},
        {"format", required_argument, 0, O_FORMAT}, {"rate", required_argument, 0, O_RATE},
        {"record", required_argument, 0, O_RECORD}, {"duration", required_argument, 0, 't'},
        {"output", required_argument, 0, 'o'}, {"pcap", required_argument, 0, O_PCAP},
        {"udp-out", required_argument, 0, O_UDPOUT}, {"plp", required_argument, 0, O_PLP},
        {"route-dir", required_argument, 0, O_ROUTE}, {"ip-input", required_argument, 0, O_IPIN}, {"ldpc-iter", required_argument, 0, O_LDPCIT}, {"threads", required_argument, 0, O_THREADS},
        {"ce-alpha", required_argument, 0, O_CEALPHA}, {"ce-linear", no_argument, 0, O_CELIN},
        {"ffe", required_argument, 0, O_FFE}, {"ffe-pre", required_argument, 0, O_FFEPRE},
        {"dfe", required_argument, 0, O_DFE}, {"pll-bw", required_argument, 0, O_PLLBW},
        {"mu-train", required_argument, 0, O_MUT}, {"mu-dd", required_argument, 0, O_MUD}, {"eq-every", required_argument, 0, O_EQEVERY},
        {"verbose", no_argument, 0, 'v'}, {"quiet", no_argument, 0, 'q'},
        {"status", required_argument, 0, O_STATUS}, {"help", no_argument, 0, 'h'},
        {0, 0, 0, 0}};
    int c;
    while ((c = getopt_long(argc, argv, "c:f:s:r:g:bi:t:o:vqh", lopts, nullptr)) != -1) {
        switch (c) {
            case 'c': channel = atoi(optarg); break;
            case 'f': acfg.freq_hz = atof(optarg); break;
            case 's': standard = optarg; break;
            case 'r': acfg.sample_rate = atof(optarg); break;
            case 'g': acfg.linearity_gain = atoi(optarg); break;
            case O_SENS: acfg.sensitivity_gain = atoi(optarg); break;
            case O_LNA: acfg.lna_gain = atoi(optarg); break;
            case O_MIXER: acfg.mixer_gain = atoi(optarg); break;
            case O_VGA: acfg.vga_gain = atoi(optarg); break;
            case O_LNAAGC: acfg.lna_agc = true; break;
            case O_MIXAGC: acfg.mixer_agc = true; break;
            case 'b': acfg.bias_tee = true; break;
            case O_SERIAL: acfg.serial = strtoull(optarg, nullptr, 16); break;
            case 'i': input = optarg; break;
            case O_FORMAT:
                if (!parse_sample_format(optarg, fmt)) {
                    LOGE("unknown format '%s'", optarg);
                    return 1;
                }
                break;
            case O_RATE: file_rate = atof(optarg); break;
            case O_RECORD: record = optarg; break;
            case 't': duration = atof(optarg); break;
            case 'o': output = optarg; break;
            case O_PCAP: pcap = optarg; break;
            case O_UDPOUT: udp_out = optarg; break;
            case O_PLP: plp_list = optarg; break;
            case O_ROUTE: route_dir = optarg; break;
            case O_IPIN: ip_input = optarg; break;
            case O_LDPCIT: ldpc_iter = std::max(1, atoi(optarg)); break;
            case O_THREADS: threads = std::max(0, atoi(optarg)); break;
            case O_CEALPHA: ce_alpha = (float)atof(optarg); break;
            case O_CELIN: ce_linear = true; break;
            case O_FFE: a1.ffe_taps = std::max(8, atoi(optarg)); break;
            case O_FFEPRE: a1.ffe_pre = std::max(0, atoi(optarg)); break;
            case O_DFE: a1.dfe_taps = std::max(0, atoi(optarg)); break;
            case O_PLLBW: a1.pll_bw_hz = atof(optarg); break;
            case O_MUT: a1.mu_train = (float)atof(optarg); break;
            case O_MUD: a1.mu_dd = (float)atof(optarg); break;
            case O_EQEVERY: a1.dd_update_every = std::max(1, atoi(optarg)); break;
            case 'v': g_verbose++; break;
            case 'q': g_verbose = 0; break;
            case O_STATUS: status_every = atof(optarg); break;
            case 'h': usage(); return 0;
            default: usage(); return 1;
        }
    }
    if (channel) {
        acfg.freq_hz = channel_to_freq(channel);
        if (acfg.freq_hz == 0) {
            LOGE("invalid channel %d", channel);
            return 1;
        }
    }
    if (standard != "atsc1" && standard != "atsc3" && standard != "auto") {
        LOGE("--standard must be atsc1, atsc3 or auto");
        return 1;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    if (!ip_input.empty()) {
        if (route_dir.empty() && udp_out.empty()) {
            LOGE("--ip-input needs --route-dir and/or --udp-out");
            return 1;
        }
        return run_ip_input(ip_input, route_dir, udp_out);
    }

    std::unique_ptr<IqSource> src;
    if (!input.empty()) {
        src = std::make_unique<FileSource>(input, fmt, file_rate);
    } else {
        if (acfg.freq_hz <= 0) {
            LOGE("give a channel (-c) or frequency (-f), or an input file (-i). See --help.");
            return 1;
        }
        src = make_airspy_source(acfg);
        if (!src) return 1;
    }
    if (!src->start()) return 1;
    const double fs = src->sample_rate();
    LOGI("source: %s", src->describe().c_str());
    if (fs < 5.9e6) LOGE("warning: %.1f MS/s is too narrow for a 6 MHz channel", fs / 1e6);

    std::unique_ptr<ByteSink> out;
    if (!output.empty()) {
        out = make_byte_sink(output);
        if (!out) return 1;
    }
    std::unique_ptr<IqRecorder> rec;
    if (!record.empty()) rec = std::make_unique<IqRecorder>(record);

    const size_t kBlock = 1 << 16;
    std::vector<cf32> buf(kBlock);
    std::vector<cf32> pre;  // samples consumed during auto-detection
    uint64_t total = 0;
    const uint64_t limit = duration > 0 ? (uint64_t)(duration * fs) : UINT64_MAX;

    auto read_block = [&](std::vector<cf32>& b) -> size_t {
        if (total >= limit) return 0;
        size_t want = (size_t)std::min<uint64_t>(b.size(), limit - total);
        size_t n = src->read(b.data(), want);
        if (rec && n) rec->write(b.data(), n);
        total += n;
        return n;
    };

    if (standard == "auto") {
        // look for the 8-VSB pilot in ~0.1 s of signal
        size_t need = std::max<size_t>(kBlock * 2, (size_t)(fs * 0.1));
        while (pre.size() < need) {
            size_t n = read_block(buf);
            if (!n) break;
            pre.insert(pre.end(), buf.begin(), buf.begin() + n);
        }
        double off = 0;
        double score = pre.size() >= kBlock * 2 ? atsc1_pilot_score(pre.data(), pre.size(), fs, &off) : 0;
        standard = score > 18 ? "atsc1" : "atsc3";
        LOGI("auto-detect: pilot score %.1f dB -> %s", score,
             standard == "atsc1" ? "ATSC 1.0 (8-VSB)" : "ATSC 3.0 (OFDM)");
    }

    TsAnalyzer tsa;
    tsa.on_report = [](const std::string& r) {
        fprintf(stderr, "Programs:\n%s", r.c_str());
        fflush(stderr);
    };

    double last_status = now_seconds();
    double t0 = last_status;
    uint64_t last_pkts = 0;

    if (standard == "atsc1") {
        Atsc1Receiver rx(fs, a1, [&](const uint8_t* pkt, bool tei) {
            tsa.push(pkt);
            if (out) out->write(pkt, 188);
            (void)tei;
        });
        if (!pre.empty()) rx.process(pre.data(), pre.size());
        pre.clear();
        pre.shrink_to_fit();
        while (!g_stop) {
            size_t n = read_block(buf);
            if (!n) break;
            rx.process(buf.data(), n);
            double now = now_seconds();
            if (status_every > 0 && now - last_status >= status_every) {
                Atsc1Status s = rx.status();
                double el = now - last_status;
                LOGI("[ATSC1] pilot %s %+.0f Hz | seg %s | field %s | clk %+.1f ppm | SNR %4.1f dB | "
                     "%5.0f pkt/s | RS fixed %llu fail %llu | drops %llu",
                     s.pilot_locked ? "ok" : "--", s.pilot_offset_hz, s.seg_locked ? "LOCK" : "----",
                     s.field_locked ? "LOCK" : "----", s.symbol_rate_ppm, s.field_locked ? s.snr_db : 0.0,
                     (s.packets - last_pkts) / el, (unsigned long long)s.corrected,
                     (unsigned long long)s.uncorrectable, (unsigned long long)src->dropped());
                last_pkts = s.packets;
                last_status = now;
            }
        }
        rx.finish();
        Atsc1Status s = rx.status();
        LOGI("done: %.1f s of samples in %.1f s, %llu TS packets (%llu uncorrectable), %llu CC errors",
             total / fs, now_seconds() - t0, (unsigned long long)s.packets,
             (unsigned long long)s.uncorrectable, (unsigned long long)tsa.cc_errors());
    } else {
        Atsc3Options a3;
        a3.pcap_path = pcap;
        a3.udp_out = udp_out;
        a3.route_dir = route_dir;
        a3.ldpc_max_iter = ldpc_iter;
        a3.threads = threads;
        a3.ce_alpha = ce_alpha;
        a3.ce_wiener = !ce_linear;
        if (!plp_list.empty()) {
            size_t p = 0;
            while (p < plp_list.size()) {
                a3.plp_filter.push_back(atoi(plp_list.c_str() + p));
                size_t q = plp_list.find(',', p);
                if (q == std::string::npos) break;
                p = q + 1;
            }
        }
        Atsc3Receiver rx(fs, a3);
        rx.on_ts_packet = [&](const uint8_t* pkt) {
            tsa.push(pkt);
            if (out) out->write(pkt, 188);
        };
        if (!pre.empty()) rx.process(pre.data(), pre.size());
        pre.clear();
        pre.shrink_to_fit();
        while (!g_stop) {
            size_t n = read_block(buf);
            if (!n) break;
            rx.process(buf.data(), n);
            double now = now_seconds();
            if (status_every > 0 && now - last_status >= status_every) {
                LOGI("[ATSC3] %s | drops %llu", rx.status_line().c_str(),
                     (unsigned long long)src->dropped());
                last_status = now;
            }
        }
        rx.finish();
        LOGI("done: %.1f s of samples in %.1f s. %s", total / fs, now_seconds() - t0,
             rx.status_line().c_str());
    }
    if (out) out->flush();
    src->stop();
    return 0;
}
