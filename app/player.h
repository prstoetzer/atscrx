// SPDX-License-Identifier: GPL-3.0-or-later
// libmpv wrapper: OpenGL rendering through the render API, live streams fed
// from memory through a custom stream protocol (atsctv://), and the track /
// playback state the UI needs.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct mpv_handle;
struct mpv_render_context;

namespace tv {

// Byte pipe between the TV engine (writer) and mpv (reader). When the reader
// falls behind (paused playback) the oldest data is dropped in whole TS
// packets, so pausing live TV works for as long as the buffer lasts.
class LiveStream {
public:
    explicit LiveStream(size_t capacity_bytes, size_t unit = 188);
    void write(const uint8_t* p, size_t n);
    int64_t read(char* buf, uint64_t n);  // blocks; 0 at end, -1 when cancelled
    void finish();                        // writer done: reader gets EOF after the data
    void cancel();                        // wake and fail the reader
    size_t buffered() const;
    uint64_t dropped() const { return dropped_; }
    uint64_t written() const { return written_; }

private:
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::deque<uint8_t> q_;
    size_t cap_, unit_;
    bool done_ = false, cancelled_ = false;
    uint64_t dropped_ = 0, written_ = 0;
};

// an extra audio stream played next to a live video stream (ATSC 3.0)
struct ExtAudio {
    std::shared_ptr<LiveStream> s;
    std::string lang, codec;
};

struct Track {
    int id = 0;
    std::string type;  // video / audio / sub
    std::string codec, lang, title;
    bool selected = false;
    int channels = 0, w = 0, h = 0;
};

struct PlayerState {
    bool idle = true, paused = false, has_video = false, seekable = false, eof = false;
    double time_pos = 0, duration = 0, volume = 100, cache_secs = 0;
    bool muted = false;
    int vw = 0, vh = 0;
    double fps = 0;
    std::string video_codec, audio_codec, audio_channels, path;
    bool interlaced = false;
    std::vector<Track> tracks;
    std::string last_error;
    // demuxer cache: the range playback can seek in (pause / rewind live TV)
    double buf_start = 0, buf_end = 0;  // seekable range (whole GOPs)
    double cache_end = 0;               // newest data received
    bool live = false;                  // playing a live stream (not a file)
    // first playback position of the current file: recordings of live
    // fragmented MP4 keep the broadcast timestamps, so they do not start at 0
    double start_time = -1;
    // seconds behind the newest data received; ~0 when watching live
    double behind() const { return live && cache_end > time_pos ? cache_end - time_pos : 0; }
};

class Player {
public:
    Player();
    ~Player();
    // get_proc_address: the GL loader (SDL_GL_GetProcAddress)
    // simple_render: skip mpv's FBO scaling pipeline (software OpenGL)
    bool init(void* (*get_proc_address)(void* ctx, const char* name), void* gl_ctx, bool null_audio,
              bool simple_render = false);
    // render the current video frame into the bound default framebuffer
    void render(int fb_w, int fb_h);
    void report_swap();
    void shutdown();  // before the GL context goes away
    // mpv wakes the UI through this (called from mpv threads)
    void set_wakeup(std::function<void()> f) { wakeup_ = std::move(f); }
    void poll();  // drain mpv events, update state

    // playback
    void play_live(std::shared_ptr<LiveStream> s, const std::vector<ExtAudio>& extra_audio = {});
    // pause buffer for live streams: minutes > 0 keeps that much on disk in dir
    void set_live_buffer(int minutes, const std::string& dir);
    // live TV: move within the buffered range (clamped); go_live jumps to the newest data
    void seek_live(double delta);
    void go_live();
    void play_file(const std::string& path);
    void stop();
    void set_pause(bool p);
    void seek(double secs, bool relative, bool exact = false);
    void set_volume(double v);
    void set_mute(bool m);
    void select_audio(int id);
    void select_sub(int id);  // 0 = off
    void set_option(const std::string& name, const std::string& value);
    void set_aspect(const std::string& a);  // "no", "16:9", "4:3"
    void set_zoom(double z);
    PlayerState state();
    // diagnostics: (section, name, value) for the player tab; reads several
    // dozen mpv properties, so call it a few times a second at most
    struct Prop {
        std::string section, name, value;
    };
    std::vector<Prop> diag_props();
    // mpv messages kept in the app log: "error", "warn" (default), "info", "v", "debug"
    void set_log_level(const std::string& lv);
    const std::string& log_level() const { return log_level_; }
    std::string get_string(const std::string& prop);  // diagnostics
    int command_string(const std::string& cmd);       // diagnostics: an mpv input command

private:
    static int open_cb(void* user, char* uri, void* info);
    mpv_handle* mpv_ = nullptr;
    mpv_render_context* rc_ = nullptr;
    std::function<void()> wakeup_;
    std::mutex m_;
    PlayerState st_;
    std::map<std::string, std::shared_ptr<LiveStream>> streams_;
    uint64_t next_id_ = 1;
    std::map<std::string, ExtAudio> ext_meta_;  // external track URL -> language / codec
    int live_buffer_min_ = 0;
    std::string log_level_ = "warn";
    bool log_stderr_ = false;
    std::string live_buffer_dir_;
    void apply_cache_options(bool live);
};

}  // namespace tv
