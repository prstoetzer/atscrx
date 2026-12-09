// SPDX-License-Identifier: GPL-3.0-or-later
// Persistent state of the TV app: settings, channel list, program guide and
// scheduled recordings (JSON files in the per-user application directory).
#pragma once

#include "json.h"
#include "psip.h"

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace tv {

std::string config_dir();        // created on demand
std::string default_rec_dir();
std::string cache_dir();  // scratch space (the live TV pause buffer)
bool make_dirs(const std::string& path);
std::string sanitize_filename(const std::string& s);
double rf_center_hz(int rf);      // US channel plan (2-69)
std::string format_time(int64_t t, bool with_date = false);  // local time, e.g. "8:30 PM"
std::string format_duration(int secs);
int64_t now_unix();

struct Settings {
    // tuner
    double sample_rate = 10e6;
    int gain_mode = 0;  // 0 linearity preset, 1 sensitivity preset, 2 manual
    int gain = 16;
    int lna = 10, mixer = 10, vga = 10;
    bool bias_tee = false;
    std::string serial;       // hex, empty = first device
    std::string virtual_dir;  // test/demo: IQ or TS files per RF channel instead of the Airspy
    int scan_first = 2, scan_last = 36;
    // playback
    std::string hwdec = "auto-safe";
    std::string deinterlace = "auto";
    double volume = 90;
    bool muted = false;
    std::string audio_lang = "eng";
    bool captions = false;
    std::string aspect = "no";
    int timeshift_minutes = 10;  // pause / rewind buffer for live TV (0 = about half a minute in memory)
    // recording
    std::string rec_dir;
    int pad_before = 60, pad_after = 120;
    // ui
    double ui_scale = 1.0;  // interface size on top of the automatic one
    bool show_clock = true;
    int osd_seconds = 5;
    // diagnostics window: open at start, tab, where it was, background opacity
    bool diag_open = false;
    int diag_tab = 0;
    double diag_x = -1, diag_y = -1, diag_w = 0, diag_h = 0;
    double diag_alpha = 0.90;
    // state
    std::string last_channel, prev_channel;
    int win_w = 1280, win_h = 720;
    bool fullscreen = false;

    Json to_json() const;
    void from_json(const Json& j);
    bool load();
    bool save() const;
};

struct Channel {
    int rf = 0;
    int standard = 1;  // 1 = ATSC 1.0, 3 = ATSC 3.0
    int major = 0, minor = 0;
    std::string name, long_name;
    int program = 0;     // ATSC 1.0 MPEG-2 program number
    int source_id = 0;   // ATSC 1.0 EIT source
    int service_id = 0;  // ATSC 3.0 SLT service id
    int service_type = 2;
    bool encrypted = false;
    std::string limit;  // ATSC 3.0: "broadband" (needs the internet), "sls?" (unknown signalling), "" playable
    bool favorite = false, hidden = false;
    std::string key() const;
    std::string number() const;  // "27.1"
    bool is_tv() const { return service_type == 2 || service_type == 1 || service_type == 0; }
    Json to_json() const;
    static Channel from_json(const Json& j);
};

class ChannelList {
public:
    bool load();
    bool save() const;
    std::vector<Channel> all() const;
    std::vector<Channel> visible() const;
    bool find(const std::string& key, Channel& out) const;
    bool find_number(int major, int minor, Channel& out) const;
    // replace the channels found on one RF channel (scan / PSIP update)
    void set_rf(int rf, const std::vector<Channel>& chs);
    void clear();
    void update(const Channel& c);  // by key (favorite / hidden / names)
    bool next(const std::string& from, int dir, Channel& out) const;
    size_t size() const;
    uint64_t version() const { return version_; }

private:
    void sort_locked();
    mutable std::mutex m_;
    std::vector<Channel> ch_;
    uint64_t version_ = 1;
};

// Program guide across all channels (keyed by channel key)
class Guide {
public:
    bool load();
    bool save() const;
    void merge(const std::string& key, const std::vector<Event>& evs);
    std::vector<Event> events(const std::string& key, int64_t from, int64_t to) const;
    bool now_next(const std::string& key, int64_t now, Event* cur, Event* next) const;
    void prune(int64_t now);
    uint64_t version() const { return version_; }

private:
    mutable std::mutex m_;
    std::map<std::string, std::map<int64_t, Event>> ev_;
    uint64_t version_ = 1;
};

struct Recording {  // scheduled recording
    int id = 0;
    std::string channel_key, channel_label, title;
    int64_t start = 0, end = 0;
    std::string state = "scheduled";  // scheduled / recording / done / failed / missed
    std::string path;
    Json to_json() const;
    static Recording from_json(const Json& j);
};

class Schedule {
public:
    bool load();
    bool save() const;
    int add(const Recording& r);
    void remove(int id);
    void update(const Recording& r);
    std::vector<Recording> all() const;
    // a scheduled entry that starts within `lead` seconds and has not ended
    bool due(int64_t now, int64_t lead, Recording& out) const;
    bool find(int id, Recording& out) const;

private:
    mutable std::mutex m_;
    std::vector<Recording> r_;
    int next_id_ = 1;
};

}  // namespace tv
