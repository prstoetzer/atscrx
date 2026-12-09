// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine.h"
#include "applog.h"

#include "common.h"

#include <algorithm>
#include <cstring>
#include <ctime>

namespace tv {

namespace {
double now_s() { return atscrx::now_seconds(); }

TunerConfig tuner_config(const Settings& s) {
    TunerConfig c;
    c.sample_rate = s.sample_rate;
    c.gain_mode = s.gain_mode;
    c.gain = s.gain;
    c.lna = s.lna;
    c.mixer = s.mixer;
    c.vga = s.vga;
    c.bias_tee = s.bias_tee;
    c.serial = s.serial.empty() ? 0 : strtoull(s.serial.c_str(), nullptr, 16);
    c.virtual_dir = s.virtual_dir;
    return c;
}
}  // namespace

Engine::Engine(Settings& s, ChannelList& cl, Guide& g, Schedule& sch) : set_(s), cl_(cl), guide_(g), sched_(sch) {
    tuner_.on_ts = [this](int gen, const uint8_t* p) { on_ts(gen, p); };
    tuner_.on_ip = [this](int gen, const uint8_t* ip, size_t n) { on_ip(gen, ip, n); };
    // a looping ATSC 3.0 recording repeats its ROUTE objects (same TOIs)
    tuner_.on_restart = [this](int gen) {
        std::lock_guard<std::mutex> lk(m_);
        if (gen == gen_ && a3_) a3_->source_restarted();
    };
}

Engine::~Engine() {
    stop_recording();
    tuner_.stop();
    std::lock_guard<std::mutex> lk(m_);
    if (live_) live_->finish();
}

bool Engine::start(std::string* err) {
    // entries left "recording" by a previous run that ended mid-recording:
    // pick them up again if the program is still on
    const int64_t now = now_unix();
    bool changed = false;
    for (auto r : sched_.all())
        if (r.state == "recording") {
            r.state = now < r.end ? "scheduled" : "done";
            sched_.update(r);
            changed = true;
        }
    if (changed) sched_.save();
    return tuner_.start(tuner_config(set_), err);
}

bool Engine::restart(std::string* err) {
    Channel cur;
    bool had;
    {
        std::lock_guard<std::mutex> lk(m_);
        had = have_ch_;
        cur = ch_;
        tuned_rf_ = 0;
        gen_ = -1;
    }
    tuner_.stop();
    if (!tuner_.start(tuner_config(set_), err)) return false;
    if (had) watch(cur);
    return true;
}

void Engine::apply_gains() { tuner_.set_gains(tuner_config(set_)); }

void Engine::post(const std::string& m) {
    msgs_.push_back(m);
    applog(LL_INFO, "app", m);
}

std::vector<std::string> Engine::take_messages() {
    std::lock_guard<std::mutex> lk(m_);
    std::vector<std::string> v;
    v.swap(msgs_);
    return v;
}

// --------------------------------------------------------------------------
void Engine::reset_counters() {
    // m_ held
    pidc_.clear();
    flowc_.clear();
    frag_port_.clear();
    ts_packets_ = ip_packets_ = ip_bytes_ = last_ts_ = last_ip_bytes_ = 0;
    ts_mbps_ = ip_mbps_ = 0;
    rates_t_ = now_s();
}

void Engine::tune_to(const Channel& ch) {
    // m_ held
    reset_counters();
    psip_.reset();
    a3_services_.clear();
    a3_services_ver_++;
    iph_ = std::make_unique<atscrx::a3::IpHandler>("");
    iph_->on_slt = [this](const std::map<int, atscrx::a3::Service>& s) {
        // called from on_ip with m_ held
        a3_services_ = s;
        a3_services_ver_++;
        if (a3_) a3_->set_services(s);
    };
    iph_->on_udp = [this](uint32_t dst, int port, const uint8_t* p, size_t n) {
        if (a3_) a3_->udp(dst, port, p, n);
    };
    tuned_rf_ = ch.rf;
    tuned_std_ = ch.standard;
    tune_time_ = now_s();
    gen_ = tuner_.tune(ch.rf, ch.standard);
}

bool Engine::watch(const Channel& ch, std::string* why) {
    std::lock_guard<std::mutex> lk(m_);
    if (rec_.active && ch.rf != tuned_rf_) {
        if (why) *why = "Recording \"" + rec_.title + "\" on " + rec_.channel + ". Stop it to change to another RF channel.";
        return false;
    }
    if (scan_.active) {
        if (why) *why = "A channel scan is running";
        return false;
    }
    inspect_ = false;
    if (live_) live_->finish();
    live_ = std::make_shared<LiveStream>((size_t)96 << 20);
    live_started_ = false;
    live_handed_ = false;
    a3_.reset();
    const bool same_mux = ch.rf == tuned_rf_ && ch.standard == tuned_std_ && gen_ >= 0;
    ch_ = ch;
    have_ch_ = true;
    if (!same_mux) tune_to(ch);
    if (ch.standard == 1) filter_.set_program(ch.program);
    else {
        filter_.set_program(-1);
        a3_ = std::make_unique<A3Feed>(ch.service_id, set_.audio_lang);
        if (!a3_services_.empty()) a3_->set_services(a3_services_);
    }
    if (set_.last_channel != ch.key()) {
        set_.prev_channel = set_.last_channel;
        set_.last_channel = ch.key();
    }
    return true;
}

void Engine::stop_watching() {
    std::lock_guard<std::mutex> lk(m_);
    if (live_) live_->finish();
    live_.reset();
    a3_.reset();
    have_ch_ = false;
    filter_.set_program(-1);
}

bool Engine::watching() const {
    std::lock_guard<std::mutex> lk(m_);
    return have_ch_;
}

Channel Engine::current() const {
    std::lock_guard<std::mutex> lk(m_);
    return ch_;
}

double Engine::tuned_for() const {
    std::lock_guard<std::mutex> lk(m_);
    return now_s() - tune_time_;
}

bool Engine::take_stream(std::shared_ptr<LiveStream>& video, std::vector<ExtAudio>& audio) {
    std::lock_guard<std::mutex> lk(m_);
    if (!have_ch_ || live_handed_) return false;
    audio.clear();
    if (ch_.standard == 1) {
        if (!live_started_) return false;
        video = live_;
    } else {
        if (!a3_ || !a3_->ready()) return false;
        video = a3_->video();
        audio = a3_->audios();
    }
    live_handed_ = true;
    return true;
}

bool Engine::a3_audio_undecodable() const {
    std::lock_guard<std::mutex> lk(m_);
    return a3_ && a3_->audio_undecodable();
}

std::string Engine::a3_audio_codec() const {
    std::lock_guard<std::mutex> lk(m_);
    return a3_ ? a3_->audio_codec() : "";
}

std::string Engine::waiting_reason() const {
    if (!tuner_.running()) return "No tuner";
    SignalInfo sig = tuner_.signal();
    std::lock_guard<std::mutex> lk(m_);
    if (scan_.active) return "Scanning for channels";
    if (!have_ch_) return "";
    char b[160];
    if (sig.standard == -1) {
        snprintf(b, sizeof b, "No signal on RF %d", tuned_rf_);
        return b;
    }
    if (sig.standard == 0 || (!sig.locked && sig.standard == 1)) {
        snprintf(b, sizeof b, "Tuning RF %d", tuned_rf_);
        return b;
    }
    if (ch_.standard == 1) {
        if (!filter_.ready()) return "Waiting for the program";
        if (!live_started_) return "Starting";
        return "";
    }
    if (!sig.locked) {
        snprintf(b, sizeof b, "Tuning RF %d (ATSC 3.0)", tuned_rf_);
        return b;
    }
    if (a3_) return a3_->status();
    return "";
}

// --------------------------------------------------------------------------
void Engine::on_ts(int gen, const uint8_t* pkt) {
    {
        std::lock_guard<std::mutex> lk(m_);
        if (gen != gen_) return;
    }
    psip_.push(pkt);
    std::lock_guard<std::mutex> lk(m_);
    if (gen != gen_) return;
    {
        // per-PID counters: packets, continuity errors, scrambling
        if (pidc_.empty()) pidc_.resize(8192);
        const int pid = ((pkt[1] & 0x1f) << 8) | pkt[2];
        PidCount& c = pidc_[(size_t)pid];
        c.packets++;
        ts_packets_++;
        if (pkt[1] & 0x80) c.tei++;
        if (pkt[3] >> 6) c.scrambled = true;
        if ((pkt[3] & 0x10) && pid != 0x1fff) {  // payload present: the continuity counter counts
            const int cc = pkt[3] & 15;
            if (c.last_cc >= 0 && cc != ((c.last_cc + 1) & 15) && cc != c.last_cc) c.cc_errors++;
            c.last_cc = cc;
        }
    }
    uint8_t out[188];
    if (have_ch_ && ch_.standard == 1 && live_ && filter_.push(pkt, out)) {
        if (!live_started_ && out[1] == 0x40 && out[2] == 0x00) live_started_ = true;  // begin at a PAT
        if (live_started_) live_->write(out, 188);
    }
    if (rec_.active && rec_fp_ && tuned_std_ == 1 && rec_filter_.push(pkt, out)) {
        if (!rec_started_ && out[1] == 0x40 && out[2] == 0x00) rec_started_ = true;
        if (rec_started_) {
            if (fwrite(out, 1, 188, rec_fp_) == 188) rec_.bytes += 188;
        }
    }
}

void Engine::on_ip(int gen, const uint8_t* ip, size_t n) {
    std::lock_guard<std::mutex> lk(m_);
    if (gen != gen_ || !iph_) return;
    ip_packets_++;
    ip_bytes_ += n;
    if (n >= 28 && (ip[0] >> 4) == 4 && ip[9] == 17) {  // UDP over IPv4: count per destination
        const size_t ihl = (size_t)(ip[0] & 15) * 4;
        if (n >= ihl + 8) {
            const uint32_t dst = (uint32_t)ip[16] << 24 | (uint32_t)ip[17] << 16 | (uint32_t)ip[18] << 8 | ip[19];
            // fragments after the first carry no UDP header: charge them to
            // the port the first fragment of the same datagram showed
            const bool more = (ip[6] >> 5) & 1;
            const int foff = ((ip[6] & 0x1f) << 8) | ip[7];
            const uint64_t fkey = (uint64_t)dst << 16 | (uint64_t)(ip[4] << 8 | ip[5]);
            int port = -1;
            if (foff == 0) {
                port = ip[ihl + 2] << 8 | ip[ihl + 3];
                if (more) {
                    frag_port_[fkey] = port;
                    if (frag_port_.size() > 256) frag_port_.erase(frag_port_.begin());
                }
            } else {
                auto it = frag_port_.find(fkey);
                if (it != frag_port_.end()) {
                    port = it->second;
                    if (!more) frag_port_.erase(it);
                }
            }
            if (port >= 0) {
                FlowCount& f = flowc_[(uint64_t)dst << 16 | (uint64_t)port];
                f.packets++;
                f.bytes += n;
            }
        }
    }
    iph_->handle(ip, n, 0);
}

void Engine::update_rates() {
    // m_ held; about once a second
    const double t = now_s(), dt = t - rates_t_;
    if (dt < 0.9) return;
    rates_t_ = t;
    // The demodulators deliver in bursts (an ATSC 3.0 frame at a time), so
    // the rates are averaged over a few seconds; the first value is taken as is.
    auto avg = [](double& r, double v, bool first) { r = first ? v : r + 0.3 * (v - r); };
    for (auto& c : pidc_) {
        if (!c.packets) continue;
        avg(c.kbps, (double)(c.packets - c.last_packets) * 188 * 8 / dt / 1000, c.last_packets == 0);
        c.last_packets = c.packets;
    }
    for (auto& kv : flowc_) {
        avg(kv.second.kbps, (double)(kv.second.bytes - kv.second.last_bytes) * 8 / dt / 1000, kv.second.last_bytes == 0);
        kv.second.last_bytes = kv.second.bytes;
    }
    avg(ts_mbps_, (double)(ts_packets_ - last_ts_) * 188 * 8 / dt / 1e6, last_ts_ == 0);
    last_ts_ = ts_packets_;
    avg(ip_mbps_, (double)(ip_bytes_ - last_ip_bytes_) * 8 / dt / 1e6, last_ip_bytes_ == 0);
    last_ip_bytes_ = ip_bytes_;
}

namespace {
const char* stream_type_name(int t) {
    switch (t) {
        case 0x01: return "MPEG-1 video";
        case 0x02: return "MPEG-2 video";
        case 0x03: return "MPEG-1 audio";
        case 0x04: return "MPEG-2 audio";
        case 0x05: return "private sections";
        case 0x06: return "PES private data";
        case 0x0b: return "DSM-CC";
        case 0x0d: return "DSM-CC sections";
        case 0x0f: return "AAC (ADTS)";
        case 0x11: return "AAC (LATM)";
        case 0x1b: return "H.264 video";
        case 0x24: return "HEVC video";
        case 0x81: return "AC-3 audio";
        case 0x82: return "SCTE subtitles";
        case 0x86: return "SCTE-35 cues";
        case 0x87: return "E-AC-3 audio";
        case 0x95: return "data service table";
        default: return "stream";
    }
}

std::string ip_str(uint32_t ip) {
    char b[24];
    snprintf(b, sizeof b, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
    return b;
}
}  // namespace

EngineDiag Engine::diag() const {
    EngineDiag d;
    d.vchannels = psip_.channels();
    d.programs = psip_.programs();
    d.tsid = psip_.tsid();
    d.eit_tables = psip_.eit_tables_seen();
    d.have_pat = psip_.have_pat();
    d.have_vct = psip_.have_vct();
    d.stt = psip_.broadcast_time();
    std::lock_guard<std::mutex> lk(m_);
    d.rf = tuned_rf_;
    d.standard = tuned_std_;
    d.watching = have_ch_;
    d.inspecting = inspect_ && !have_ch_;
    if (have_ch_) d.channel = ch_.number() + " " + ch_.name;
    // PIDs, labelled from the PAT/PMTs
    std::map<int, std::string> what = {{0x0000, "PAT"},
                                       {0x0001, "CAT"},
                                       {0x0002, "TSDT"},
                                       {0x0010, "DVB NIT"},
                                       {0x0011, "DVB SDT / BAT"},
                                       {0x0012, "DVB EIT"},
                                       {0x0014, "DVB TDT / TOT"},
                                       {0x1ffb, "PSIP (MGT, VCT, STT, RRT)"},
                                       {0x1fff, "null packets"}};
    for (auto& kv : d.programs) {
        const ProgramInfo& p = kv.second;
        char b[96];
        snprintf(b, sizeof b, "PMT, program %d%s", p.number, p.encrypted ? " (encrypted)" : "");
        what[p.pmt_pid] = b;
        for (auto& e : p.es) {
            std::string w = stream_type_name(e.type);
            snprintf(b, sizeof b, " (0x%02x), program %d", e.type, p.number);
            w += b;
            if (!e.lang.empty()) w += ", " + e.lang;
            if (e.pid == p.pcr_pid) w += ", PCR";
            what[e.pid] = w;
        }
        if (p.pcr_pid && !what.count(p.pcr_pid)) what[p.pcr_pid] = "PCR, program " + std::to_string(p.number);
    }
    for (size_t pid = 0; pid < pidc_.size(); pid++) {
        const PidCount& c = pidc_[pid];
        if (!c.packets) continue;
        PidStat s;
        s.pid = (int)pid;
        s.packets = c.packets;
        s.cc_errors = c.cc_errors;
        s.tei = c.tei;
        s.scrambled = c.scrambled;
        s.kbps = c.kbps;
        auto w = what.find((int)pid);
        s.what = w != what.end() ? w->second : pid >= 0x1ac0 && pid < 0x1ffb ? "PSIP (EIT / ETT)" : "";
        d.pids.push_back(s);
    }
    d.ts_packets = ts_packets_;
    d.ts_mbps = ts_mbps_;
    // UDP flows, labelled from the SLT
    for (auto& kv : flowc_) {
        FlowStat f;
        f.ip = (uint32_t)(kv.first >> 16);
        f.port = (int)(kv.first & 0xffff);
        f.packets = kv.second.packets;
        f.bytes = kv.second.bytes;
        f.kbps = kv.second.kbps;
        if (f.ip == 0xe000173c && f.port == 4937) f.what = "LLS (service list, system time, signatures)";
        for (auto& sv : a3_services_)
            if (sv.second.sls_ip == ip_str(f.ip) && sv.second.sls_port == f.port)
                f.what = std::string(sv.second.protocol == 2 ? "MMTP: " : "ROUTE: ") +
                         std::to_string(sv.second.major) + "." + std::to_string(sv.second.minor) + " " +
                         sv.second.name + " (signalling and media)";
        d.flows.push_back(f);
    }
    d.ip_packets = ip_packets_;
    d.ip_mbps = ip_mbps_;
    for (auto& kv : a3_services_) d.services.push_back(kv.second);
    if (iph_) {
        d.lls = iph_->lls_info();
        d.ip_fragments = iph_->fragments();
        d.ip_reassembled = iph_->reassembled();
    }
    if (a3_) {
        d.have_feed = true;
        d.feed = a3_->diag();
        // MMTP sessions the MPT points to (assets outside the SLS session)
        for (auto& f : d.flows) {
            if (!f.what.empty()) continue;
            for (auto& a : d.feed.mmt_assets)
                if (a.ip == f.ip && a.port == f.port) {
                    auto sv = a3_services_.find(a.service);
                    f.what = "MMTP: " + (sv != a3_services_.end() ? std::to_string(sv->second.major) + "." +
                                                                        std::to_string(sv->second.minor) + " " +
                                                                        sv->second.name
                                                                  : std::string("service ") + std::to_string(a.service)) +
                             " (media, from the MPT)";
                    break;
                }
        }
    }
    return d;
}

bool Engine::inspect_rf(int rf, std::string* why) {
    std::lock_guard<std::mutex> lk(m_);
    if (rec_.active) {
        if (why) *why = "Stop the recording first";
        return false;
    }
    if (scan_.active) {
        if (why) *why = "A channel scan is running";
        return false;
    }
    if (live_) live_->finish();
    live_.reset();
    a3_.reset();
    have_ch_ = false;
    filter_.set_program(-1);
    inspect_ = true;
    Channel c;
    c.rf = rf;
    c.standard = 0;
    tune_to(c);
    return true;
}

double Engine::mux_mbps() const {
    std::lock_guard<std::mutex> lk(m_);
    return std::max(ts_mbps_, ip_mbps_);
}

bool Engine::inspecting() const {
    std::lock_guard<std::mutex> lk(m_);
    return inspect_ && !have_ch_;
}

// --------------------------------------------------------------------------
std::vector<Channel> Engine::channels_from_mux(int rf) const {
    std::vector<Channel> v;
    if (tuned_std_ == 3) {
        std::lock_guard<std::mutex> lk(m_);
        for (auto& kv : a3_services_) {
            const auto& s = kv.second;
            Channel c;
            c.rf = rf;
            c.standard = 3;
            c.major = s.major;
            c.minor = s.minor;
            c.name = s.name;
            c.service_id = s.id;
            c.service_type = s.category == 1 ? 2 : s.category == 2 ? 3 : 4;
            c.encrypted = s.is_protected;
            c.hidden = s.hidden || (s.category != 1 && s.category != 2);
            // what keeps an open receiver from playing it
            c.limit = !s.broadcast ? "broadband" : s.protocol != 1 && s.protocol != 2 ? "sls?" :
                      s.broadband_required ? "broadband" : "";
            v.push_back(c);
        }
        return v;
    }
    auto progs = psip_.programs();
    auto vcs = psip_.channels();
    for (auto& vc : vcs) {
        if (vc.service_type == 0x04) continue;  // data only
        Channel c;
        c.rf = rf;
        c.standard = 1;
        c.major = vc.major;
        c.minor = vc.minor;
        c.name = vc.name;
        c.long_name = vc.long_name;
        c.program = vc.program;
        c.source_id = vc.source_id;
        c.service_type = vc.service_type;
        c.hidden = vc.hidden;
        auto p = progs.find(vc.program);
        c.encrypted = vc.access_controlled || (p != progs.end() && p->second.encrypted);
        v.push_back(c);
    }
    if (v.empty()) {
        // no PSIP: fall back to the MPEG-2 programs
        for (auto& kv : progs) {
            bool video = false;
            for (auto& e : kv.second.es)
                if (e.type == 0x02 || e.type == 0x1B || e.type == 0x24) video = true;
            Channel c;
            c.rf = rf;
            c.standard = 1;
            c.program = kv.first;
            c.name = "RF " + std::to_string(rf);
            c.service_type = video ? 2 : 3;
            c.encrypted = kv.second.encrypted;
            v.push_back(c);
        }
    }
    return v;
}

void Engine::update_channels_from_mux() {
    int rf, std_;
    {
        std::lock_guard<std::mutex> lk(m_);
        rf = tuned_rf_;
        std_ = tuned_std_;
    }
    if (rf <= 0) return;
    const uint64_t pv = psip_.version();
    uint64_t av;
    {
        std::lock_guard<std::mutex> lk(m_);
        av = a3_services_ver_;
    }
    if (pv == psip_seen_ver_ && av == a3_seen_ver_) return;
    // let the tables settle a little before acting on them
    if (now_s() - last_guide_merge_ < 1.0) return;
    last_guide_merge_ = now_s();
    psip_seen_ver_ = pv;
    a3_seen_ver_ = av;
    if (std_ == 1) {
        if (!psip_.have_vct() && !psip_.have_pat()) return;
        // guide data for every virtual channel on this multiplex
        for (auto& vc : psip_.channels()) {
            Channel c;
            c.rf = rf;
            c.standard = 1;
            c.program = vc.program;
            guide_.merge(c.key(), psip_.events(vc.source_id));
        }
    }
    if (scan_.active) return;
    // channel line-up changes (new or renamed subchannels)
    auto found = channels_from_mux(rf);
    if (found.empty() || (std_ == 1 && !psip_.have_vct())) return;
    std::vector<Channel> old;
    for (auto& c : cl_.all())
        if (c.rf == rf && c.standard == std_) old.push_back(c);
    bool same = old.size() == found.size();
    for (size_t i = 0; same && i < found.size(); i++) {
        bool hit = false;
        for (auto& o : old)
            if (o.key() == found[i].key() && o.name == found[i].name && o.major == found[i].major &&
                o.minor == found[i].minor && o.encrypted == found[i].encrypted && o.limit == found[i].limit)
                hit = true;
        same = hit;
    }
    if (!same && !old.empty()) {
        // keep the other standard's channels on this RF
        std::vector<Channel> keep;
        for (auto& c : cl_.all())
            if (c.rf == rf && c.standard != std_) keep.push_back(c);
        keep.insert(keep.end(), found.begin(), found.end());
        cl_.set_rf(rf, keep);
        cl_.save();
    }
}

// --------------------------------------------------------------------------
void Engine::start_scan(int first, int last) {
    std::vector<int> rfs;
    for (int rf = first; rf <= last; rf++) rfs.push_back(rf);
    start_scan(rfs, false);
}

void Engine::start_scan(const std::vector<int>& rfs, bool keep) {
    if (rfs.empty()) return;
    std::lock_guard<std::mutex> lk(m_);
    if (rec_.active) {
        post("Stop the recording before scanning");
        return;
    }
    resume_key_ = have_ch_ ? ch_.key() : set_.last_channel;
    if (live_) live_->finish();
    live_.reset();
    a3_.reset();
    have_ch_ = false;
    inspect_ = false;
    scan_before_.clear();
    for (auto& c : cl_.all()) scan_before_.push_back(c.key());
    scan_ = ScanState();
    scan_.active = true;
    scan_.keep = keep;
    scan_.rfs = rfs;
    scan_.idx = 0;
    scan_.first = *std::min_element(rfs.begin(), rfs.end());
    scan_.last = *std::max_element(rfs.begin(), rfs.end());
    scan_.rf = rfs[0];
    scan_.status = "Starting";
    Channel c;
    c.rf = rfs[0];
    c.standard = 0;
    tune_to(c);
    scan_t0_ = now_s();
    scan_start_t_ = scan_t0_;
}

void Engine::cancel_scan() {
    std::lock_guard<std::mutex> lk(m_);
    if (!scan_.active) return;
    scan_.cancelled = true;
    scan_finish("Stopped");
}

void Engine::scan_finish(const char* status) {
    // m_ held
    scan_.active = false;
    scan_.done = true;
    scan_.progress = scan_.cancelled ? scan_.progress : 1;
    scan_.status = status;
    scan_.elapsed = now_s() - scan_start_t_;
    tuned_rf_ = 0;
    gen_ = -1;
    // what changed in the channel list
    std::vector<std::string> after;
    for (auto& c : cl_.all()) after.push_back(c.key());
    scan_.added = scan_.removed = 0;
    for (auto& k : after)
        if (std::find(scan_before_.begin(), scan_before_.end(), k) == scan_before_.end()) scan_.added++;
    for (auto& k : scan_before_)
        if (std::find(after.begin(), after.end(), k) == after.end()) scan_.removed++;
    cl_.save();
    guide_.save();
}

ScanState Engine::scan_state() const {
    std::lock_guard<std::mutex> lk(m_);
    return scan_;
}

void Engine::scan_step() {
    ScanState st;
    {
        std::lock_guard<std::mutex> lk(m_);
        if (!scan_.active) return;
        st = scan_;
    }
    const double t = now_s() - scan_t0_;
    SignalInfo sig = tuner_.signal();
    bool done = false;
    std::string status;
    if (t < 0.4) return;
    if (sig.standard == -1) done = true;
    else if (sig.standard == 1) {
        status = "ATSC 1.0 signal, reading PSIP";
        if (psip_.have_vct() && (psip_.eit_tables_seen() >= 1 || t > 3.5)) done = true;
        else if (t > 7 || (t > 3 && !sig.locked)) done = true;
    } else if (sig.standard == 3) {
        size_t ns;
        atscrx::a3::LlsInfo li;
        {
            std::lock_guard<std::mutex> lk(m_);
            ns = a3_services_.size();
            if (iph_) li = iph_->lls_info();
        }
        // every LLS group (channel sharing: one per broadcaster) sends its
        // own SLT; group_count_minus1 says how many there are
        int slt_groups = (int)li.slt_xml.size();
        if (!sig.locked) status = "ATSC 3.0 signal, decoding";
        else if (li.packets == 0) status = "ATSC 3.0 decoding, waiting for the low-level signalling";
        else {
            char b[96];
            snprintf(b, sizeof b, "ATSC 3.0: reading the service list (%d of %d)", slt_groups,
                     std::max(1, li.group_count));
            status = b;
        }
        if (ns > 0 && t > 1.0 && slt_groups >= li.group_count) done = true;
        else if (ns > 0 && t > 8) done = true;
        else if (!sig.locked && t > 7) done = true;  // nothing decodes
        else if (t > 15) done = true;
    } else if (t > 4) {
        done = true;
    } else {
        status = "Looking for a signal";
    }
    {
        std::lock_guard<std::mutex> lk(m_);
        scan_.status = status;
        const double span = (double)std::max<size_t>(1, scan_.rfs.size());
        scan_.progress = std::min(1.0, ((double)scan_.idx + std::min(1.0, t / 6.0)) / span);
        scan_.elapsed = now_s() - scan_start_t_;
    }
    if (!done) return;
    // record what this RF channel carries
    {
        std::lock_guard<std::mutex> lk(m_);
        tuned_std_ = sig.standard == 3 ? 3 : 1;
    }
    std::vector<Channel> chs;
    if (sig.standard == 1 || sig.standard == 3) chs = channels_from_mux(st.rf);
    if (sig.standard == 1) {
        for (auto& vc : psip_.channels()) {
            Channel c;
            c.rf = st.rf;
            c.standard = 1;
            c.program = vc.program;
            guide_.merge(c.key(), psip_.events(vc.source_id));
        }
    }
    {
        std::lock_guard<std::mutex> lk(m_);
        if (!scan_.active) return;  // stopped meanwhile
    }
    if (!chs.empty() || !st.keep) cl_.set_rf(st.rf, chs);
    std::lock_guard<std::mutex> lk(m_);
    if (!scan_.active) return;
    ScanResult r;
    r.rf = st.rf;
    r.standard = sig.standard == 1 || sig.standard == 3 ? sig.standard : -1;
    r.snr = sig.snr_db;
    r.locked = sig.locked;
    r.level_dbfs = sig.level_dbfs;
    r.freq_mhz = sig.freq_hz / 1e6;
    r.seconds = t;
    if (sig.standard == 1) r.what = !chs.empty() ? "ATSC 1.0" : sig.locked ? "ATSC 1.0, no PSIP channels" : "ATSC 1.0 pilot, no lock";
    else if (sig.standard == 3) r.what = !chs.empty() ? "ATSC 3.0" : sig.locked ? "ATSC 3.0, no service list" : "ATSC 3.0 bootstrap, no data";
    else r.what = "no signal";
    int vis = 0;
    for (auto& c : chs) {
        if (c.hidden) continue;
        vis++;
        if (!r.names.empty()) r.names += ", ";
        r.names += c.number() + " " + c.name;
        if (c.encrypted) r.names += " (DRM)";
        else if (c.limit == "broadband") r.names += " (internet)";
    }
    r.channels = vis;
    scan_.results.push_back(r);
    if (!chs.empty()) {
        scan_.found.push_back(r);
        scan_.total += vis;
    }
    if (st.idx + 1 >= st.rfs.size()) {
        scan_finish("Done");
        char b[96];
        snprintf(b, sizeof b, "Scan complete: %d channels", scan_.total);
        post(b);
        return;
    }
    scan_.idx = st.idx + 1;
    scan_.rf = scan_.rfs[scan_.idx];
    Channel c;
    c.rf = scan_.rf;
    c.standard = 0;
    tune_to(c);
    scan_t0_ = now_s();
}

// --------------------------------------------------------------------------
bool Engine::start_recording(const std::string& title, int schedule_id, std::string* err) {
    std::lock_guard<std::mutex> lk(m_);
    if (rec_.active) {
        if (err) *err = "Already recording";
        return false;
    }
    if (!have_ch_) {
        if (err) *err = "Nothing to record";
        return false;
    }
    std::string dir = set_.rec_dir.empty() ? default_rec_dir() : set_.rec_dir;
    if (!make_dirs(dir)) {
        if (err) *err = "Cannot create " + dir;
        return false;
    }
    time_t now = time(nullptr);
    struct tm lt;
    localtime_r(&now, &lt);
    char ts[32];
    strftime(ts, sizeof ts, "%Y-%m-%d %H%M", &lt);
    std::string label = ch_.number() + " " + ch_.name;
    std::string name = sanitize_filename(label + " - " + (title.empty() ? "Recording" : title) + " - " + ts);
    std::string path = dir + "/" + name + (ch_.standard == 1 ? ".ts" : ".mp4");
    rec_fp_ = fopen(path.c_str(), "wb");
    if (!rec_fp_) {
        if (err) *err = "Cannot write " + path;
        return false;
    }
    rec_ = RecState();
    rec_.active = true;
    rec_.path = path;
    rec_.title = title.empty() ? "Recording" : title;
    rec_.channel = label;
    rec_.started = now_s();
    rec_.schedule_id = schedule_id;
    if (ch_.standard == 1) {
        rec_filter_.set_program(ch_.program);
        rec_started_ = false;
    } else if (a3_) {
        std::string apath = dir + "/" + name + ".audio.mp4";
        rec_fp2_ = fopen(apath.c_str(), "wb");
        auto vi = a3_->init_segment(0), ai = a3_->init_segment(1);
        if (!vi.empty()) fwrite(vi.data(), 1, vi.size(), rec_fp_);
        if (rec_fp2_ && !ai.empty()) fwrite(ai.data(), 1, ai.size(), rec_fp2_);
        // segments from now on (the feed calls this with m_ held)
        a3_->tap = [this](int comp, const uint8_t* p, size_t n) {
            if (comp > 1) return;  // the recording keeps the preferred audio track
            FILE* f = comp == 0 ? rec_fp_ : rec_fp2_;
            if (f && fwrite(p, 1, n, f) == n) rec_.bytes += n;
        };
        // AC-4: also keep the audio decoded, so the recording plays anywhere
        if (a3_->preferred_audio_transcoded()) {
            std::string dpath = dir + "/" + name + ".audio.mka";
            rec_fp3_ = fopen(dpath.c_str(), "wb");
            rec_path3_ = dpath;
            if (rec_fp3_)
                a3_->set_audio_recorder([this](const uint8_t* p, size_t n) {
                    if (rec_fp3_ && fwrite(p, 1, n, rec_fp3_) == n) rec_.bytes += n;
                });
        }
    }
    post("Recording \"" + rec_.title + "\"");
    return true;
}

void Engine::stop_recording() {
    std::lock_guard<std::mutex> lk(m_);
    if (!rec_.active) return;
    if (a3_) {
        a3_->tap = nullptr;
        a3_->set_audio_recorder(nullptr);
    }
    if (rec_fp_) fclose(rec_fp_);
    if (rec_fp2_) fclose(rec_fp2_);
    if (rec_fp3_) {
        // nothing decoded (the AC-4 never played): leave the original audio only
        const bool empty = ftell(rec_fp3_) == 0;
        fclose(rec_fp3_);
        if (empty) remove(rec_path3_.c_str());
    }
    rec_fp_ = rec_fp2_ = rec_fp3_ = nullptr;
    rec_filter_.set_program(-1);
    rec_.active = false;
    post("Recording saved: " + rec_.path.substr(rec_.path.rfind('/') + 1));
}

RecState Engine::recording() const {
    std::lock_guard<std::mutex> lk(m_);
    return rec_;
}

void Engine::schedule_step() {
    const int64_t now = now_unix();
    RecState rs = recording();
    // finish the running scheduled recording
    if (rs.active && rs.schedule_id) {
        Recording r;
        if (sched_.find(rs.schedule_id, r) && now >= r.end + set_.pad_after) {
            stop_recording();
            r.state = "done";
            r.path = rs.path;
            sched_.update(r);
            sched_.save();
        }
    }
    // mark missed entries
    bool changed = false;
    for (auto r : sched_.all())
        if (r.state == "scheduled" && r.end + set_.pad_after < now) {
            r.state = "missed";
            sched_.update(r);
            changed = true;
        }
    if (changed) sched_.save();
    if (rs.active) return;
    Recording r;
    if (!sched_.due(now, set_.pad_before, r)) return;
    Channel ch;
    if (!cl_.find(r.channel_key, ch)) {
        r.state = "failed";
        sched_.update(r);
        sched_.save();
        std::lock_guard<std::mutex> lk(m_);
        post("Cannot record \"" + r.title + "\": channel not found");
        return;
    }
    {
        std::lock_guard<std::mutex> lk(m_);
        if (scan_.active) return;
    }
    if (!watching() || current().key() != ch.key()) {
        watch(ch);
        std::lock_guard<std::mutex> lk(m_);
        post("Recording \"" + r.title + "\": switched to " + ch.number());
    }
    std::string err;
    if (start_recording(r.title, r.id, &err)) {
        r.state = "recording";
        r.path = recording().path;
    } else {
        r.state = "failed";
        std::lock_guard<std::mutex> lk(m_);
        post("Recording failed: " + err);
    }
    sched_.update(r);
    sched_.save();
}

void Engine::tick() {
    {
        std::lock_guard<std::mutex> lk(m_);
        update_rates();
    }
    scan_step();
    update_channels_from_mux();
    schedule_step();
    if (now_s() - last_guide_save_ > 300) {
        last_guide_save_ = now_s();
        guide_.prune(now_unix());
        guide_.save();
    }
}

}  // namespace tv
