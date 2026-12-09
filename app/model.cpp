// SPDX-License-Identifier: GPL-3.0-or-later
#include "model.h"

#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <ctime>

namespace tv {

// ===========================================================================
static std::string home() {
    const char* h = getenv("HOME");
    return h && *h ? h : ".";
}

bool make_dirs(const std::string& path) {
    std::string cur;
    for (size_t i = 0; i < path.size(); i++) {
        cur += path[i];
        if (path[i] == '/' || i + 1 == path.size()) {
            if (cur == "/") continue;
            if (mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) return false;
        }
    }
    return true;
}

std::string config_dir() {
    static std::string dir;
    if (!dir.empty()) return dir;
    if (const char* o = getenv("ATSCTV_CONFIG_DIR")) dir = o;
#ifdef __APPLE__
    else dir = home() + "/Library/Application Support/ATSC TV";
#else
    else if (const char* x = getenv("XDG_CONFIG_HOME")) dir = std::string(x) + "/atsctv";
    else dir = home() + "/.config/atsctv";
#endif
    make_dirs(dir);
    return dir;
}

std::string cache_dir() {
    std::string dir;
#ifdef __APPLE__
    dir = home() + "/Library/Caches/ATSC TV";
#else
    if (const char* x = getenv("XDG_CACHE_HOME")) dir = std::string(x) + "/atsctv";
    else dir = home() + "/.cache/atsctv";
#endif
    make_dirs(dir);
    return dir;
}

std::string default_rec_dir() {
#ifdef __APPLE__
    return home() + "/Movies/ATSC TV";
#else
    return home() + "/Videos/ATSC TV";
#endif
}

std::string sanitize_filename(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' ||
            c == '|' || (unsigned char)c < 32)
            o += '_';
        else o += c;
    }
    while (!o.empty() && (o.back() == ' ' || o.back() == '.')) o.pop_back();
    return o.empty() ? "untitled" : o;
}

double rf_center_hz(int rf) {
    if (rf >= 2 && rf <= 4) return (57 + 6 * (rf - 2)) * 1e6;
    if (rf >= 5 && rf <= 6) return (79 + 6 * (rf - 5)) * 1e6;
    if (rf >= 7 && rf <= 13) return (177 + 6 * (rf - 7)) * 1e6;
    if (rf >= 14 && rf <= 69) return (473 + 6 * (rf - 14)) * 1e6;
    return 0;
}

int64_t now_unix() { return (int64_t)time(nullptr); }

std::string format_time(int64_t t, bool with_date) {
    time_t tt = (time_t)t;
    struct tm lt;
    localtime_r(&tt, &lt);
    char b[64];
    int h = lt.tm_hour % 12;
    if (h == 0) h = 12;
    if (with_date) {
        char d[32];
        strftime(d, sizeof d, "%a %b %e", &lt);
        snprintf(b, sizeof b, "%s %d:%02d %s", d, h, lt.tm_min, lt.tm_hour < 12 ? "AM" : "PM");
    } else {
        snprintf(b, sizeof b, "%d:%02d %s", h, lt.tm_min, lt.tm_hour < 12 ? "AM" : "PM");
    }
    return b;
}

std::string format_duration(int s) {
    char b[32];
    if (s >= 3600) snprintf(b, sizeof b, "%d:%02d:%02d", s / 3600, (s / 60) % 60, s % 60);
    else snprintf(b, sizeof b, "%d:%02d", s / 60, s % 60);
    return b;
}

// ===========================================================================
Json Settings::to_json() const {
    Json j = Json::object();
    j["sample_rate"] = sample_rate;
    j["gain_mode"] = gain_mode;
    j["gain"] = gain;
    j["lna"] = lna;
    j["mixer"] = mixer;
    j["vga"] = vga;
    j["bias_tee"] = bias_tee;
    j["serial"] = serial;
    j["virtual_dir"] = virtual_dir;
    j["scan_first"] = scan_first;
    j["scan_last"] = scan_last;
    j["hwdec"] = hwdec;
    j["deinterlace"] = deinterlace;
    j["volume"] = volume;
    j["muted"] = muted;
    j["audio_lang"] = audio_lang;
    j["captions"] = captions;
    j["aspect"] = aspect;
    j["rec_dir"] = rec_dir;
    j["pad_before"] = pad_before;
    j["pad_after"] = pad_after;
    j["ui_scale"] = ui_scale;
    j["layout_version"] = 2;
    j["show_clock"] = show_clock;
    j["osd_seconds"] = osd_seconds;
    j["timeshift_minutes"] = timeshift_minutes;
    j["diag_open"] = diag_open;
    j["diag_tab"] = diag_tab;
    j["diag_x"] = diag_x;
    j["diag_y"] = diag_y;
    j["diag_w"] = diag_w;
    j["diag_h"] = diag_h;
    j["diag_alpha"] = diag_alpha;
    j["last_channel"] = last_channel;
    j["prev_channel"] = prev_channel;
    j["win_w"] = win_w;
    j["win_h"] = win_h;
    j["fullscreen"] = fullscreen;
    return j;
}

void Settings::from_json(const Json& j) {
    Settings d;
    sample_rate = j["sample_rate"].num(d.sample_rate);
    gain_mode = j["gain_mode"].i(d.gain_mode);
    gain = j["gain"].i(d.gain);
    lna = j["lna"].i(d.lna);
    mixer = j["mixer"].i(d.mixer);
    vga = j["vga"].i(d.vga);
    bias_tee = j["bias_tee"].b(d.bias_tee);
    serial = j["serial"].str();
    virtual_dir = j["virtual_dir"].str();
    scan_first = j["scan_first"].i(d.scan_first);
    scan_last = j["scan_last"].i(d.scan_last);
    hwdec = j["hwdec"].str(d.hwdec);
    deinterlace = j["deinterlace"].str(d.deinterlace);
    volume = j["volume"].num(d.volume);
    muted = j["muted"].b(false);
    audio_lang = j["audio_lang"].str(d.audio_lang);
    captions = j["captions"].b(false);
    aspect = j["aspect"].str(d.aspect);
    rec_dir = j["rec_dir"].str();
    pad_before = j["pad_before"].i(d.pad_before);
    pad_after = j["pad_after"].i(d.pad_after);
    ui_scale = std::max(0.5, std::min(2.0, j["ui_scale"].num(1.0)));
    show_clock = j["show_clock"].b(true);
    osd_seconds = j["osd_seconds"].i(d.osd_seconds);
    timeshift_minutes = std::max(0, std::min(120, (int)j["timeshift_minutes"].i(d.timeshift_minutes)));
    diag_open = j["diag_open"].b(false);
    diag_tab = std::max(0, std::min(5, (int)j["diag_tab"].i(0)));
    diag_x = j["diag_x"].num(-1);
    diag_y = j["diag_y"].num(-1);
    diag_w = j["diag_w"].num(0);
    diag_h = j["diag_h"].num(0);
    diag_alpha = std::max(0.3, std::min(1.0, j["diag_alpha"].num(d.diag_alpha)));
    // Before layout version 2 the interface was laid out twice too large on
    // Retina displays: an interface size or diagnostics window geometry chosen
    // then would be wrong now, so they start over once.
    if (j["layout_version"].i(1) < 2) {
        ui_scale = 1.0;
        diag_x = diag_y = -1;
        diag_w = diag_h = 0;
    }
    last_channel = j["last_channel"].str();
    prev_channel = j["prev_channel"].str();
    win_w = j["win_w"].i(d.win_w);
    win_h = j["win_h"].i(d.win_h);
    fullscreen = j["fullscreen"].b(false);
}

bool Settings::load() {
    Json j;
    if (!load_json_file(config_dir() + "/settings.json", j)) return false;
    from_json(j);
    return true;
}

bool Settings::save() const { return save_json_file(config_dir() + "/settings.json", to_json()); }

// ===========================================================================
std::string Channel::key() const {
    char b[64];
    if (standard == 3) snprintf(b, sizeof b, "a3:%d:%d", rf, service_id);
    else snprintf(b, sizeof b, "a1:%d:%d", rf, program);
    return b;
}

std::string Channel::number() const {
    char b[32];
    if (major > 0) snprintf(b, sizeof b, "%d.%d", major, minor);
    else snprintf(b, sizeof b, "RF %d-%d", rf, standard == 3 ? service_id : program);
    return b;
}

Json Channel::to_json() const {
    Json j = Json::object();
    j["rf"] = rf;
    j["standard"] = standard;
    j["major"] = major;
    j["minor"] = minor;
    j["name"] = name;
    if (!long_name.empty()) j["long_name"] = long_name;
    j["program"] = program;
    j["source_id"] = source_id;
    j["service_id"] = service_id;
    j["service_type"] = service_type;
    j["encrypted"] = encrypted;
    if (!limit.empty()) j["limit"] = limit;
    j["favorite"] = favorite;
    j["hidden"] = hidden;
    return j;
}

Channel Channel::from_json(const Json& j) {
    Channel c;
    c.rf = j["rf"].i();
    c.standard = j["standard"].i(1);
    c.major = j["major"].i();
    c.minor = j["minor"].i();
    c.name = j["name"].str();
    c.long_name = j["long_name"].str();
    c.program = j["program"].i();
    c.source_id = j["source_id"].i();
    c.service_id = j["service_id"].i();
    c.service_type = j["service_type"].i(2);
    c.encrypted = j["encrypted"].b();
    c.limit = j["limit"].str();
    if (c.limit == "mmt") c.limit.clear();  // saved by 0.4.x: MMT services play now
    c.favorite = j["favorite"].b();
    c.hidden = j["hidden"].b();
    return c;
}

void ChannelList::sort_locked() {
    std::stable_sort(ch_.begin(), ch_.end(), [](const Channel& a, const Channel& b) {
        int am = a.major > 0 ? a.major : 10000 + a.rf, bm = b.major > 0 ? b.major : 10000 + b.rf;
        if (am != bm) return am < bm;
        if (a.minor != b.minor) return a.minor < b.minor;
        return a.standard < b.standard;
    });
}

bool ChannelList::load() {
    Json j;
    if (!load_json_file(config_dir() + "/channels.json", j)) return false;
    std::lock_guard<std::mutex> lk(m_);
    ch_.clear();
    for (auto& c : j["channels"].items()) ch_.push_back(Channel::from_json(c));
    sort_locked();
    version_++;
    return true;
}

bool ChannelList::save() const {
    Json j = Json::object();
    Json a = Json::array();
    {
        std::lock_guard<std::mutex> lk(m_);
        for (auto& c : ch_) a.push(c.to_json());
    }
    j["version"] = 1;
    j["channels"] = a;
    return save_json_file(config_dir() + "/channels.json", j);
}

std::vector<Channel> ChannelList::all() const {
    std::lock_guard<std::mutex> lk(m_);
    return ch_;
}

std::vector<Channel> ChannelList::visible() const {
    std::lock_guard<std::mutex> lk(m_);
    std::vector<Channel> v;
    for (auto& c : ch_)
        if (!c.hidden) v.push_back(c);
    return v;
}

bool ChannelList::find(const std::string& key, Channel& out) const {
    std::lock_guard<std::mutex> lk(m_);
    for (auto& c : ch_)
        if (c.key() == key) {
            out = c;
            return true;
        }
    return false;
}

bool ChannelList::find_number(int major, int minor, Channel& out) const {
    std::lock_guard<std::mutex> lk(m_);
    // prefer ATSC 1.0 when a station simulcasts the same number on 3.0
    const Channel* best = nullptr;
    for (auto& c : ch_)
        if (c.major == major && (minor < 0 || c.minor == minor)) {
            if (!best || (best->standard == 3 && c.standard == 1)) best = &c;
            if (minor < 0) break;
        }
    if (!best) return false;
    out = *best;
    return true;
}

void ChannelList::set_rf(int rf, const std::vector<Channel>& chs) {
    std::lock_guard<std::mutex> lk(m_);
    // keep user flags of channels that stay
    std::map<std::string, Channel> old;
    for (auto& c : ch_)
        if (c.rf == rf) old[c.key()] = c;
    ch_.erase(std::remove_if(ch_.begin(), ch_.end(), [&](const Channel& c) { return c.rf == rf; }), ch_.end());
    for (Channel c : chs) {
        auto it = old.find(c.key());
        if (it != old.end()) {
            c.favorite = it->second.favorite;
            c.hidden = it->second.hidden;
        }
        ch_.push_back(c);
    }
    sort_locked();
    version_++;
}

void ChannelList::clear() {
    std::lock_guard<std::mutex> lk(m_);
    ch_.clear();
    version_++;
}

void ChannelList::update(const Channel& c) {
    std::lock_guard<std::mutex> lk(m_);
    for (auto& x : ch_)
        if (x.key() == c.key()) x = c;
    version_++;
}

bool ChannelList::next(const std::string& from, int dir, Channel& out) const {
    std::lock_guard<std::mutex> lk(m_);
    std::vector<const Channel*> v;
    for (auto& c : ch_)
        if (!c.hidden) v.push_back(&c);
    if (v.empty()) return false;
    int idx = -1;
    for (size_t i = 0; i < v.size(); i++)
        if (v[i]->key() == from) idx = (int)i;
    int n = (int)v.size();
    int j = idx < 0 ? 0 : ((idx + dir) % n + n) % n;
    out = *v[j];
    return true;
}

size_t ChannelList::size() const {
    std::lock_guard<std::mutex> lk(m_);
    return ch_.size();
}

// ===========================================================================
static Json event_json(const Event& e) {
    Json j = Json::object();
    j["start"] = e.start;
    j["duration"] = e.duration;
    j["title"] = e.title;
    if (!e.desc.empty()) j["desc"] = e.desc;
    if (!e.rating.empty()) j["rating"] = e.rating;
    if (!e.genre.empty()) j["genre"] = e.genre;
    if (e.cc) j["cc"] = true;
    return j;
}

static Event event_from(const Json& j) {
    Event e;
    e.start = j["start"].i64();
    e.duration = j["duration"].i();
    e.title = j["title"].str();
    e.desc = j["desc"].str();
    e.rating = j["rating"].str();
    e.genre = j["genre"].str();
    e.cc = j["cc"].b();
    return e;
}

bool Guide::load() {
    Json j;
    if (!load_json_file(config_dir() + "/guide.json", j)) return false;
    std::lock_guard<std::mutex> lk(m_);
    ev_.clear();
    for (auto& kv : j["channels"].members())
        for (auto& e : kv.second.items()) {
            Event ev = event_from(e);
            ev_[kv.first][ev.start] = ev;
        }
    version_++;
    return true;
}

bool Guide::save() const {
    Json j = Json::object();
    Json chs = Json::object();
    {
        std::lock_guard<std::mutex> lk(m_);
        const int64_t now = now_unix();
        for (auto& kv : ev_) {
            Json a = Json::array();
            for (auto& e : kv.second)
                if (e.second.end() > now) a.push(event_json(e.second));
            if (a.size()) chs[kv.first] = a;
        }
    }
    j["channels"] = chs;
    return save_json_file(config_dir() + "/guide.json", j);
}

void Guide::merge(const std::string& key, const std::vector<Event>& evs) {
    if (evs.empty()) return;
    std::lock_guard<std::mutex> lk(m_);
    auto& m = ev_[key];
    for (auto& e : evs) {
        if (e.duration <= 0) continue;
        // drop stale entries overlapping the new event
        for (auto it = m.begin(); it != m.end();) {
            const Event& o = it->second;
            if (o.start != e.start && o.start < e.end() && e.start < o.end()) it = m.erase(it);
            else ++it;
        }
        Event n = e;
        auto it = m.find(e.start);
        if (it != m.end() && n.desc.empty()) n.desc = it->second.desc;
        m[e.start] = n;
    }
    version_++;
}

std::vector<Event> Guide::events(const std::string& key, int64_t from, int64_t to) const {
    std::lock_guard<std::mutex> lk(m_);
    std::vector<Event> v;
    auto it = ev_.find(key);
    if (it == ev_.end()) return v;
    for (auto& kv : it->second)
        if (kv.second.end() > from && kv.second.start < to) v.push_back(kv.second);
    return v;
}

bool Guide::now_next(const std::string& key, int64_t now, Event* cur, Event* next) const {
    std::lock_guard<std::mutex> lk(m_);
    auto it = ev_.find(key);
    if (it == ev_.end()) return false;
    bool found = false;
    for (auto& kv : it->second) {
        const Event& e = kv.second;
        if (e.start <= now && now < e.end()) {
            if (cur) *cur = e;
            found = true;
        } else if (e.start > now) {
            if (next) *next = e;
            return true;
        }
    }
    return found;
}

void Guide::prune(int64_t now) {
    std::lock_guard<std::mutex> lk(m_);
    for (auto& kv : ev_)
        for (auto it = kv.second.begin(); it != kv.second.end();) {
            if (it->second.end() < now - 6 * 3600) it = kv.second.erase(it);
            else ++it;
        }
}

// ===========================================================================
Json Recording::to_json() const {
    Json j = Json::object();
    j["id"] = id;
    j["channel_key"] = channel_key;
    j["channel_label"] = channel_label;
    j["title"] = title;
    j["start"] = start;
    j["end"] = end;
    j["state"] = state;
    j["path"] = path;
    return j;
}

Recording Recording::from_json(const Json& j) {
    Recording r;
    r.id = j["id"].i();
    r.channel_key = j["channel_key"].str();
    r.channel_label = j["channel_label"].str();
    r.title = j["title"].str();
    r.start = j["start"].i64();
    r.end = j["end"].i64();
    r.state = j["state"].str("scheduled");
    r.path = j["path"].str();
    return r;
}

bool Schedule::load() {
    Json j;
    if (!load_json_file(config_dir() + "/schedule.json", j)) return false;
    std::lock_guard<std::mutex> lk(m_);
    r_.clear();
    for (auto& x : j["recordings"].items()) {
        Recording r = Recording::from_json(x);
        if (r.state == "recording") r.state = "failed";  // app quit while recording
        r_.push_back(r);
        next_id_ = std::max(next_id_, r.id + 1);
    }
    return true;
}

bool Schedule::save() const {
    Json j = Json::object();
    Json a = Json::array();
    {
        std::lock_guard<std::mutex> lk(m_);
        for (auto& r : r_) a.push(r.to_json());
    }
    j["recordings"] = a;
    return save_json_file(config_dir() + "/schedule.json", j);
}

int Schedule::add(const Recording& r) {
    std::lock_guard<std::mutex> lk(m_);
    Recording x = r;
    x.id = next_id_++;
    r_.push_back(x);
    std::sort(r_.begin(), r_.end(), [](const Recording& a, const Recording& b) { return a.start < b.start; });
    return x.id;
}

void Schedule::remove(int id) {
    std::lock_guard<std::mutex> lk(m_);
    r_.erase(std::remove_if(r_.begin(), r_.end(), [&](const Recording& r) { return r.id == id; }), r_.end());
}

void Schedule::update(const Recording& r) {
    std::lock_guard<std::mutex> lk(m_);
    for (auto& x : r_)
        if (x.id == r.id) x = r;
}

std::vector<Recording> Schedule::all() const {
    std::lock_guard<std::mutex> lk(m_);
    return r_;
}

bool Schedule::due(int64_t now, int64_t lead, Recording& out) const {
    std::lock_guard<std::mutex> lk(m_);
    for (auto& r : r_)
        if (r.state == "scheduled" && r.start - lead <= now && now < r.end) {
            out = r;
            return true;
        }
    return false;
}

bool Schedule::find(int id, Recording& out) const {
    std::lock_guard<std::mutex> lk(m_);
    for (auto& r : r_)
        if (r.id == id) {
            out = r;
            return true;
        }
    return false;
}

}  // namespace tv
