// SPDX-License-Identifier: GPL-3.0-or-later
#include "a3feed.h"

#include "common.h"
#include "xmlscan.h"

#include <algorithm>
#include <cstring>

namespace tv {

using atscrx::attr;
using atscrx::scan_tags;

namespace {

std::string basename_of(const std::string& s) {
    size_t p = s.rfind('/');
    return p == std::string::npos ? s : s.substr(p + 1);
}

std::string replace_all(std::string s, const std::string& a, const std::string& b) {
    size_t p = 0;
    while ((p = s.find(a, p)) != std::string::npos) {
        s.replace(p, a.size(), b);
        p += b.size();
    }
    return s;
}

bool contains_fourcc(const std::vector<uint8_t>& v, const char* cc) {
    if (v.size() < 4) return false;
    for (size_t i = 0; i + 4 <= v.size(); i++)
        if (!memcmp(&v[i], cc, 4)) return true;
    return false;
}

}  // namespace

A3Feed::A3Feed(int service_id, const std::string& lang)
    : service_(service_id), lang_(lang), route_(""), mmt_("") {
    route_.on_object = [this](int svc, const std::string& name, const uint8_t* p, size_t n) {
        on_object(svc, name, p, n);
    };
    mmt_.on_media = [this](const atscrx::a3::MmtAsset& a, const uint8_t* p, size_t n, bool init) {
        on_mmt_media(a, p, n, init);
    };
    mmt_.on_assets = [this](int svc) {
        if (svc != service_) return;
        std::lock_guard<std::mutex> lk(m_);
        have_mmt_ = true;
        have_sls_ = true;
    };
    comp_[0].out = std::make_shared<LiveStream>((size_t)128 << 20, 1);
    // audio: room for decoded AC-4 (16-bit PCM) while the player starts
    for (int c = 1; c < kMaxComp; c++) comp_[c].out = std::make_shared<LiveStream>((size_t)32 << 20, 1);
}

// a stream the player can open: segments have arrived and, for AC-4 decoded
// here, decoded audio exists (an empty stream would hold mpv up for ever)
bool A3Feed::Comp::playable() const { return started && (!ac4 || ac4->has_output()); }

bool A3Feed::Comp::is_ac4() const {
    return codecs.compare(0, 4, "ac-4") == 0 || contains_fourcc(init, "ac-4");
}

void A3Feed::set_services(const std::map<int, atscrx::a3::Service>& s) {
    // only the selected service: other services' objects are not reassembled
    std::map<int, atscrx::a3::Service> one;
    auto it = s.find(service_);
    if (it != s.end()) {
        one[service_] = it->second;
        std::lock_guard<std::mutex> lk(m_);
        have_svc_ = true;
        svc_broadcast_ = it->second.broadcast;
        svc_bb_ = it->second.broadband_required;
        svc_prot_ = it->second.is_protected;
        svc_protocol_ = it->second.protocol;
    }
    route_.set_services(one);
    mmt_.set_services(one);
}

void A3Feed::udp(uint32_t dst, int port, const uint8_t* p, size_t n) {
    route_.udp(dst, port, p, n);
    mmt_.udp(dst, port, p, n);
}
void A3Feed::source_restarted() {
    route_.forget_objects();
    mmt_.forget();
}

// The component an MMT asset plays in: video in 0; audio in the order of
// preference (language, decodable, main role) among the assets the MPT lists.
int A3Feed::mmt_slot(const atscrx::a3::MmtAsset& a) {
    if (a.kind == "video") return comp_[0].active ? -1 : 0;
    if (a.kind != "audio") return -1;  // captions are not shown
    auto score = [&](const atscrx::a3::MmtAsset& x) {
        int sc = 0;
        if (!lang_.empty() && x.lang.compare(0, 2, lang_.substr(0, 2)) == 0) sc += 2;
        const std::string codec = !x.codec.empty() ? x.codec : x.type;
        if (codec != "ac-4" || ac4_supported()) sc += 4;
        if (x.role <= 0) sc += 1;  // main (or not said)
        return sc;
    };
    std::vector<atscrx::a3::MmtAsset> all = mmt_.assets(service_);
    std::vector<const atscrx::a3::MmtAsset*> auds;
    for (auto& x : all)
        if (x.kind == "audio") auds.push_back(&x);
    std::stable_sort(auds.begin(), auds.end(), [&](const atscrx::a3::MmtAsset* l, const atscrx::a3::MmtAsset* r) {
        return score(*l) > score(*r);
    });
    int want = -1;
    for (size_t i = 0; i < auds.size(); i++)
        if (auds[i]->ip == a.ip && auds[i]->port == a.port && auds[i]->packet_id == a.packet_id) want = 1 + (int)i;
    if (want >= 1 && want < kMaxComp && !comp_[want].active) return want;
    for (int c = 1; c < kMaxComp; c++)
        if (!comp_[c].active) return c;
    return -1;
}

void A3Feed::on_mmt_media(const atscrx::a3::MmtAsset& a, const uint8_t* p, size_t n, bool is_init) {
    if (a.service != service_) return;
    std::lock_guard<std::mutex> lk(m_);
    have_mmt_ = true;
    have_sls_ = true;
    objects_++;
    auto it = mmt_comp_.find(a.packet_id);
    if (it == mmt_comp_.end()) {
        if (!is_init) return;
        const int c = mmt_slot(a);
        if (c < 0) return;
        it = mmt_comp_.emplace(a.packet_id, c).first;
        Comp& k = comp_[c];
        k.active = true;
        k.kind = a.kind;
        k.lang = a.lang;
        k.rep_id = !a.asset_id.empty() ? a.asset_id : "packet_id " + std::to_string(a.packet_id);
        k.media_prefix = "packet_id " + std::to_string(a.packet_id);
        k.media_suffix.clear();
        LOGV("ATSC3 play: MMT %s asset %s (packet_id %d, %s%s%s) as component %d", a.kind.c_str(),
             k.rep_id.c_str(), a.packet_id, a.codec.c_str(), a.lang.empty() ? "" : ", ", a.lang.c_str(), c);
    }
    Comp& k = comp_[it->second];
    k.codecs = !a.codec.empty() ? a.codec : a.type;
    if (!a.lang.empty()) k.lang = a.lang;
    k.prot = k.prot || a.prot;
    feed(it->second, p, n, is_init);
}

FeedDiag A3Feed::diag() const {
    FeedDiag d;
    d.route = route_.stats();
    d.mmt_stats = mmt_.stats();
    d.mmt_assets = mmt_.assets(service_);
    for (auto& c : mmt_.contents(service_)) {
        FeedContentDiag x;
        x.type = c.type;
        x.version = c.version;
        x.uri = c.uri;
        x.bytes = c.data.size();
        x.count = c.count;
        d.mmt_contents.push_back(x);
    }
    std::lock_guard<std::mutex> lk(m_);
    d.service = service_;
    d.mmt = svc_protocol_ == 2 || have_mmt_;
    d.have_sls = have_sls_;
    d.have_mpd = have_mpd_;
    d.objects = objects_;
    d.mpd_bytes = mpd_.size();
    const double t = atscrx::now_seconds();
    for (int c = 0; c < kMaxComp; c++) {
        const Comp& k = comp_[c];
        if (!k.active) continue;
        FeedCompDiag x;
        x.kind = k.kind;
        x.codecs = k.codecs;
        x.lang = k.lang;
        x.rep_id = k.rep_id;
        x.media = k.media_prefix + "*" + k.media_suffix;
        x.prot = k.prot;
        x.started = k.started;
        x.playable = k.playable();
        x.segments = k.segments;
        x.age = k.first_seg_time > 0 ? t - k.first_seg_time : 0;
        if (k.out) {
            x.buffered = k.out->buffered();
            x.bytes_out = k.out->written();
            x.dropped = k.out->dropped();
        }
        if (k.ac4) {
            x.ac4 = true;
            x.ac4_failed = k.ac4->failed();
            x.ac4_unsupported = k.ac4->unsupported();
            x.ac4_channels = k.ac4->channels();
            x.ac4_mask = k.ac4->channel_mask();
            x.ac4_rate = k.ac4->sample_rate();
            x.ac4_frames = k.ac4->frames();
            x.ac4_errors = k.ac4->errors();
            x.ac4_error = k.ac4->error();
        }
        d.comps.push_back(std::move(x));
    }
    return d;
}

void A3Feed::on_object(int svc, const std::string& name, const uint8_t* p, size_t n) {
    if (svc != service_) return;
    std::lock_guard<std::mutex> lk(m_);
    objects_++;
    const bool sls = name.compare(0, 4, "sls/") == 0;
    const bool mpd = name.size() > 4 && name.compare(name.size() - 4, 4, ".mpd") == 0;
    if (sls) have_sls_ = true;
    if (mpd) {
        std::string x((const char*)p, n);
        if (x != mpd_) {
            mpd_ = x;
            parse_mpd(x);
        }
        // media that arrived before the MPD
        auto early = std::move(early_);
        early_.clear();
        for (auto& e : early) {
            bool init = false;
            int c = match(e.first, &init);
            if (c >= 0) feed(c, e.second.data(), e.second.size(), init);
        }
        return;
    }
    if (sls) return;
    bool init = false;
    int c = match(name, &init);
    if (c < 0) {
        if (!have_mpd_) {
            early_.emplace_back(name, std::vector<uint8_t>(p, p + n));
            while (early_.size() > 16) early_.pop_front();
        }
        return;
    }
    feed(c, p, n, init);
}

int A3Feed::match(const std::string& name, bool* is_init) const {
    const std::string b = basename_of(name);
    for (int c = 0; c < kMaxComp; c++) {
        const Comp& k = comp_[c];
        if (!k.active) continue;
        if (!k.init_name.empty() && b == basename_of(k.init_name)) {
            *is_init = true;
            return c;
        }
        const std::string pre = basename_of(k.media_prefix);
        if (!pre.empty() && b.size() >= pre.size() + k.media_suffix.size() && b.compare(0, pre.size(), pre) == 0 &&
            b.compare(b.size() - k.media_suffix.size(), k.media_suffix.size(), k.media_suffix) == 0) {
            *is_init = false;
            return c;
        }
    }
    return -1;
}

void A3Feed::feed(int c, const uint8_t* p, size_t n, bool is_init) {
    Comp& k = comp_[c];
    if (is_init) {
        std::vector<uint8_t> v(p, p + n);
        if (contains_fourcc(v, "encv") || contains_fourcc(v, "enca")) k.prot = true;
        if (k.init.empty()) k.init = v;
        // queued segments can go now
        if (!k.started) {
            auto pend = std::move(k.pending);
            k.pending.clear();
            for (auto& s : pend) feed(c, s.data(), s.size(), false);
        }
        return;
    }
    if (k.init.empty()) {
        k.pending.emplace_back(p, p + n);
        while (k.pending.size() > 3) k.pending.pop_front();
        return;
    }
    if (!k.started) {
        if (c > 0 && k.is_ac4() && ac4_supported()) {
            // FFmpeg has no AC-4 decoder: decode here, hand mpv PCM
            k.ac4 = std::make_unique<Ac4Audio>(k.out, k.lang);
            k.ac4->init_segment(k.init.data(), k.init.size());
            if (c == 1 && audio_rec_) k.ac4->set_recorder(audio_rec_);
        } else {
            k.out->write(k.init.data(), k.init.size());
        }
        if (tap) tap(c, k.init.data(), k.init.size());
        k.started = true;
        k.first_seg_time = atscrx::now_seconds();
    }
    if (k.ac4) k.ac4->media_segment(p, n);
    else k.out->write(p, n);
    if (tap) tap(c, p, n);
    k.segments++;
}

bool A3Feed::preferred_audio_transcoded() const {
    std::lock_guard<std::mutex> lk(m_);
    return comp_[1].active && comp_[1].is_ac4() && ac4_supported();
}

void A3Feed::set_audio_recorder(std::function<void(const uint8_t*, size_t)> rec) {
    std::lock_guard<std::mutex> lk(m_);
    audio_rec_ = rec;
    if (comp_[1].ac4) comp_[1].ac4->set_recorder(rec);
}

void A3Feed::parse_mpd(const std::string& xml) {
    struct Rep {
        std::string id, codecs, mime;
        double bw = 0;
        std::string init, media;
    };
    struct Set {
        std::string type, mime, lang, codecs, init, media;
        bool prot = false;
        std::vector<Rep> reps;
    };
    std::vector<Set> sets;
    Set* cur = nullptr;
    Rep* rep = nullptr;
    scan_tags(xml, [&](const std::string& name, const std::string& a, bool end) {
        if (name == "AdaptationSet") {
            if (end) {
                cur = nullptr;
                return;
            }
            sets.emplace_back();
            cur = &sets.back();
            cur->type = attr(a, "contentType");
            cur->mime = attr(a, "mimeType");
            cur->lang = attr(a, "lang");
            cur->codecs = attr(a, "codecs");
        } else if (name == "Representation" && cur) {
            if (end) {
                rep = nullptr;
                return;
            }
            cur->reps.emplace_back();
            rep = &cur->reps.back();
            rep->id = attr(a, "id");
            rep->codecs = attr(a, "codecs");
            rep->mime = attr(a, "mimeType");
            rep->bw = atof(attr(a, "bandwidth").c_str());
        } else if (name == "SegmentTemplate" && cur && !end) {
            std::string ini = attr(a, "initialization"), med = attr(a, "media");
            if (rep) {
                rep->init = ini;
                rep->media = med;
            } else {
                cur->init = ini;
                cur->media = med;
            }
        } else if (name == "ContentProtection" && cur && !end) {
            cur->prot = true;
        }
    });
    auto kind_of = [](const Set& s, const Rep* r) {
        std::string t = s.type;
        std::string m = !s.mime.empty() ? s.mime : r ? r->mime : "";
        if (t.empty()) t = m.compare(0, 5, "video") == 0 ? "video" : m.compare(0, 5, "audio") == 0 ? "audio" : "";
        return t;
    };
    int best_v = -1;
    std::vector<std::pair<int, int>> auds;  // (score, set)
    for (size_t i = 0; i < sets.size(); i++) {
        const Set& s = sets[i];
        if (s.reps.empty()) continue;
        std::string k = kind_of(s, &s.reps[0]);
        if (k == "video" && best_v < 0) best_v = (int)i;
        if (k == "audio") {
            std::string codecs = !s.codecs.empty() ? s.codecs : s.reps[0].codecs;
            int score = 0;
            if (!lang_.empty() && s.lang.compare(0, 2, lang_.substr(0, 2)) == 0) score += 2;
            // prefer what can be decoded: AC-4 needs this build's decoder
            if (codecs.compare(0, 4, "ac-4") != 0 || ac4_supported()) score += 4;
            auds.emplace_back(score, (int)i);
        }
    }
    // preferred first; ties keep the MPD order (main audio is usually listed first)
    std::stable_sort(auds.begin(), auds.end(), [](const std::pair<int, int>& a, const std::pair<int, int>& b) {
        return a.first > b.first;
    });
    auto setup = [&](Comp& c, int si, const char* kind) {
        c.active = false;
        if (si < 0) return;
        const Set& s = sets[si];
        const Rep* r = &s.reps[0];
        for (auto& x : s.reps)
            if (x.bw > r->bw) r = &x;
        std::string ini = !r->init.empty() ? r->init : s.init;
        std::string med = !r->media.empty() ? r->media : s.media;
        ini = replace_all(ini, "$RepresentationID$", r->id);
        med = replace_all(med, "$RepresentationID$", r->id);
        size_t d = med.find('$');
        if (med.empty() || d == std::string::npos) return;
        size_t e = med.find('$', d + 1);
        c.active = true;
        c.kind = kind;
        c.codecs = !r->codecs.empty() ? r->codecs : s.codecs;
        c.lang = s.lang;
        c.rep_id = r->id;
        c.init_name = ini;
        c.media_prefix = med.substr(0, d);
        c.media_suffix = e == std::string::npos ? "" : med.substr(e + 1);
        c.prot = c.prot || s.prot;
    };
    setup(comp_[0], best_v, "video");
    for (int c = 1; c < kMaxComp; c++) setup(comp_[c], c - 1 < (int)auds.size() ? auds[c - 1].second : -1, "audio");
    have_mpd_ = true;
    std::string al;
    for (int c = 1; c < kMaxComp; c++)
        if (comp_[c].active) al += " " + comp_[c].rep_id + " [" + comp_[c].codecs + "] " + comp_[c].lang + ";";
    LOGV("ATSC3 play: video %s [%s] init '%s' media '%s*%s'; audio:%s", comp_[0].rep_id.c_str(),
         comp_[0].codecs.c_str(), comp_[0].init_name.c_str(), comp_[0].media_prefix.c_str(),
         comp_[0].media_suffix.c_str(), al.empty() ? " none" : al.c_str());
}

bool A3Feed::ready() const {
    std::lock_guard<std::mutex> lk(m_);
    const Comp& v = comp_[0];
    // encrypted (A3SA) video cannot be decoded: the player gets nothing and
    // the status says why
    if (!v.started || v.prot) return false;
    bool all = true;
    for (int c = 1; c < kMaxComp; c++) {
        const Comp& a = comp_[c];
        // AC-4 the decoder has given up on will never play: don't wait for it
        const bool given_up = (a.ac4 && (a.ac4->failed() || a.ac4->unsupported())) || a.prot;
        if (a.active && !a.playable() && !given_up) all = false;
    }
    // give the audio flows a few seconds to deliver their first segments
    return all || atscrx::now_seconds() - v.first_seg_time > 4.0;
}

std::vector<ExtAudio> A3Feed::audios() const {
    std::lock_guard<std::mutex> lk(m_);
    std::vector<ExtAudio> v;
    for (int c = 1; c < kMaxComp; c++)
        if (comp_[c].active && comp_[c].playable() && !comp_[c].prot)
            v.push_back(ExtAudio{comp_[c].out, comp_[c].lang, comp_[c].codecs});
    return v;
}

bool A3Feed::audio_undecodable() const {
    std::lock_guard<std::mutex> lk(m_);
    bool any = false;
    for (int c = 1; c < kMaxComp; c++)
        if (comp_[c].active) {
            any = true;
            if (!comp_[c].is_ac4()) return false;
            // decodable here, unless the decoder has given up on it (object
            // audio, or nothing in it decodes)
            if (ac4_supported() &&
                !(comp_[c].ac4 && (comp_[c].ac4->unsupported() || comp_[c].ac4->failed())))
                return false;
        }
    return any;
}

bool A3Feed::encrypted() const {
    std::lock_guard<std::mutex> lk(m_);
    for (auto& c : comp_)
        if (c.active && c.prot) return true;
    return false;
}

std::vector<uint8_t> A3Feed::init_segment(int c) const {
    std::lock_guard<std::mutex> lk(m_);
    return c >= 0 && c < kMaxComp ? comp_[c].init : std::vector<uint8_t>();
}

std::string A3Feed::audio_codec() const {
    std::lock_guard<std::mutex> lk(m_);
    return comp_[1].active ? comp_[1].codecs : "";
}

std::string A3Feed::status() const {
    std::lock_guard<std::mutex> lk(m_);
    if (have_svc_ && !svc_broadcast_) return "No broadcast signalling: this service is delivered over the internet only";
    if (have_svc_ && svc_protocol_ == 2) {  // MMT
        if (!have_mmt_) {
            if (svc_prot_) return "Waiting for the MMT signalling (the service list marks it encrypted)";
            return "Waiting for the MMT signalling";
        }
        for (auto& c : comp_)
            if (c.active && c.prot) return "This service is encrypted (A3SA DRM) and cannot be played";
        if (!comp_[0].active) return "Waiting for the video asset";
        if (!comp_[0].started) return "Waiting for video MPUs";
        return "";
    }
    if (have_svc_ && svc_protocol_ != 1) return "Cannot play: unknown service signalling protocol";
    if (!have_sls_ && !have_mpd_) {
        if (have_svc_ && svc_prot_) return "Waiting for the service signalling (the service list marks it encrypted)";
        return "Waiting for the service signalling";
    }
    if (!have_mpd_) return "Waiting for the DASH manifest";
    if (!comp_[0].active) return "This service has no video";
    for (auto& c : comp_)
        if (c.active && c.prot) return "This service is encrypted (A3SA DRM) and cannot be played";
    if (!comp_[0].started) return svc_bb_ ? "Waiting for video segments (this service may need internet access)"
                                          : "Waiting for video segments";
    return "";
}

}  // namespace tv
