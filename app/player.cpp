// SPDX-License-Identifier: GPL-3.0-or-later
#include "player.h"
#include "applog.h"

#include <mpv/client.h>
#include <mpv/render_gl.h>
#include <mpv/stream_cb.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace tv {

// ===========================================================================
LiveStream::LiveStream(size_t cap, size_t unit) : cap_(std::max<size_t>(unit, cap / unit * unit)), unit_(unit) {}

void LiveStream::write(const uint8_t* p, size_t n) {
    std::lock_guard<std::mutex> lk(m_);
    if (done_ || cancelled_) return;
    q_.insert(q_.end(), p, p + n);
    written_ += n;
    if (q_.size() > cap_) {
        size_t drop = q_.size() - cap_;
        drop = std::min(q_.size(), (drop + unit_ - 1) / unit_ * unit_);
        q_.erase(q_.begin(), q_.begin() + drop);
        dropped_ += drop;
    }
    cv_.notify_all();
}

int64_t LiveStream::read(char* buf, uint64_t n) {
    std::unique_lock<std::mutex> lk(m_);
    cv_.wait(lk, [&] { return !q_.empty() || done_ || cancelled_; });
    if (cancelled_) return -1;
    if (q_.empty()) return 0;
    size_t k = (size_t)std::min<uint64_t>(n, q_.size());
    std::copy(q_.begin(), q_.begin() + k, buf);
    q_.erase(q_.begin(), q_.begin() + k);
    return (int64_t)k;
}

void LiveStream::finish() {
    std::lock_guard<std::mutex> lk(m_);
    done_ = true;
    cv_.notify_all();
}

void LiveStream::cancel() {
    std::lock_guard<std::mutex> lk(m_);
    cancelled_ = true;
    cv_.notify_all();
}

size_t LiveStream::buffered() const {
    std::lock_guard<std::mutex> lk(m_);
    return q_.size();
}

// ===========================================================================
namespace {

struct Cookie {
    std::shared_ptr<LiveStream> s;
};

int64_t s_read(void* c, char* buf, uint64_t n) { return static_cast<Cookie*>(c)->s->read(buf, n); }
void s_close(void* c) { delete static_cast<Cookie*>(c); }
void s_cancel(void* c) { static_cast<Cookie*>(c)->s->cancel(); }

struct OpenCtx {
    std::mutex* m;
    std::map<std::string, std::shared_ptr<LiveStream>>* streams;
};

int s_open(void* user, char* uri, mpv_stream_cb_info* info) {
    auto* ctx = static_cast<OpenCtx*>(user);
    std::shared_ptr<LiveStream> s;
    {
        std::lock_guard<std::mutex> lk(*ctx->m);
        auto it = ctx->streams->find(uri);
        if (it == ctx->streams->end()) return MPV_ERROR_LOADING_FAILED;
        s = it->second;
    }
    info->cookie = new Cookie{s};
    info->read_fn = s_read;
    info->close_fn = s_close;
    info->cancel_fn = s_cancel;
    info->seek_fn = nullptr;
    info->size_fn = nullptr;
    return 0;
}

std::string node_str(const mpv_node& n) { return n.format == MPV_FORMAT_STRING && n.u.string ? n.u.string : ""; }
int64_t node_int(const mpv_node& n) {
    if (n.format == MPV_FORMAT_INT64) return n.u.int64;
    if (n.format == MPV_FORMAT_DOUBLE) return (int64_t)n.u.double_;
    return 0;
}
bool node_flag(const mpv_node& n) { return n.format == MPV_FORMAT_FLAG && n.u.flag; }

OpenCtx g_open_ctx;  // one player per process

}  // namespace

Player::Player() {}

Player::~Player() { shutdown(); }

void Player::shutdown() {
    {
        std::lock_guard<std::mutex> lk(m_);
        for (auto& kv : streams_) kv.second->cancel();
        streams_.clear();
    }
    if (rc_) mpv_render_context_free(rc_);
    rc_ = nullptr;
    if (mpv_) mpv_terminate_destroy(mpv_);
    mpv_ = nullptr;
}

bool Player::init(void* (*gpa)(void*, const char*), void* gl_ctx, bool null_audio, bool simple_render) {
    mpv_ = mpv_create();
    if (!mpv_) return false;
    auto opt = [&](const char* k, const char* v) {
        int r = mpv_set_option_string(mpv_, k, v);
        if (r < 0) fprintf(stderr, "mpv option %s=%s: %s\n", k, v, mpv_error_string(r));
        return r >= 0;
    };
    // options that only some mpv versions have
    auto opt_quiet = [&](const char* k, const char* v) { return mpv_set_option_string(mpv_, k, v) >= 0; };
    opt("config", "no");
    opt("load-scripts", "no");
    opt_quiet("load-stats-overlay", "no");
    opt_quiet("load-console", "no");
    opt_quiet("load-osd-console", "no");
    opt_quiet("load-auto-profiles", "no");
    opt("ytdl", "no");
    opt("vo", "libmpv");
    opt("hwdec", "auto-safe");
    opt("idle", "yes");
    opt("input-default-bindings", "no");
    opt("input-vo-keyboard", "no");
    opt("osc", "no");
    opt("osd-level", "0");
    opt("terminal", "no");
    opt("audio-file-auto", "no");
    // External audio (ATSC 3.0 DASH audio, decoded AC-4 in Matroska) goes
    // through libavformat like the video: mpv's own Matroska demuxer never
    // delivers packets from the non-seekable live AC-4 stream.
    opt("audio-demuxer", "lavf");
    opt("sub-auto", "no");
    opt("cache", "yes");
    opt("demuxer-max-bytes", "64MiB");
    opt("demuxer-lavf-analyzeduration", "1");
    opt("demuxer-lavf-probesize", "2000000");
    opt("sub-font-size", "44");
    opt("sub-border-size", "2.5");
    if (!opt_quiet("deinterlace", "auto")) opt("deinterlace", "yes");
    if (simple_render) opt("gpu-dumb-mode", "yes");
    if (null_audio) opt("ao", "null");
    // diagnostics: extra mpv options, "name=value,name=value"
    if (const char* extra = getenv("ATSCTV_MPV_OPTS")) {
        std::string all = extra;
        size_t pos = 0;
        while (pos <= all.size()) {
            size_t e = all.find(',', pos);
            if (e == std::string::npos) e = all.size();
            std::string kv = all.substr(pos, e - pos);
            size_t eq = kv.find('=');
            if (eq != std::string::npos) opt(kv.substr(0, eq).c_str(), kv.substr(eq + 1).c_str());
            pos = e + 1;
        }
    }
    if (mpv_initialize(mpv_) < 0) return false;
    if (const char* lv = getenv("ATSCTV_MPV_LOG")) {
        log_level_ = lv;
        log_stderr_ = true;
    }
    mpv_request_log_messages(mpv_, log_level_.c_str());
    g_open_ctx.m = &m_;
    g_open_ctx.streams = &streams_;
    mpv_stream_cb_add_ro(mpv_, "atsctv", &g_open_ctx, s_open);

    mpv_opengl_init_params gl{gpa, gl_ctx};
    mpv_render_param params[] = {{MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_OPENGL},
                                 {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gl},
                                 {MPV_RENDER_PARAM_INVALID, nullptr}};
    if (mpv_render_context_create(&rc_, mpv_, params) < 0) {
        fprintf(stderr, "mpv: cannot create the OpenGL render context\n");
        return false;
    }
    mpv_set_wakeup_callback(
        mpv_, [](void* p) { if (static_cast<Player*>(p)->wakeup_) static_cast<Player*>(p)->wakeup_(); }, this);
    mpv_render_context_set_update_callback(
        rc_, [](void* p) { if (static_cast<Player*>(p)->wakeup_) static_cast<Player*>(p)->wakeup_(); }, this);
    mpv_observe_property(mpv_, 1, "pause", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv_, 2, "idle-active", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv_, 3, "time-pos", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv_, 4, "duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv_, 5, "volume", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv_, 6, "mute", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv_, 7, "track-list", MPV_FORMAT_NODE);
    mpv_observe_property(mpv_, 8, "video-params", MPV_FORMAT_NODE);
    mpv_observe_property(mpv_, 9, "video-codec", MPV_FORMAT_STRING);
    mpv_observe_property(mpv_, 10, "audio-codec-name", MPV_FORMAT_STRING);
    mpv_observe_property(mpv_, 11, "audio-params/hr-channels", MPV_FORMAT_STRING);
    mpv_observe_property(mpv_, 12, "seekable", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv_, 13, "demuxer-cache-duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv_, 14, "container-fps", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv_, 15, "eof-reached", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv_, 16, "video-frame-info/interlaced", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv_, 17, "path", MPV_FORMAT_STRING);
    mpv_observe_property(mpv_, 18, "demuxer-cache-state", MPV_FORMAT_NODE);
    return true;
}

void Player::render(int w, int h) {
    if (!rc_) return;
    mpv_opengl_fbo fbo{0, w, h, 0};
    int flip = 1;
    mpv_render_param p[] = {{MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
                            {MPV_RENDER_PARAM_FLIP_Y, &flip},
                            {MPV_RENDER_PARAM_INVALID, nullptr}};
    mpv_render_context_render(rc_, p);
}

void Player::report_swap() {
    if (rc_) mpv_render_context_report_swap(rc_);
}

void Player::poll() {
    if (!mpv_) return;
    if (rc_) mpv_render_context_update(rc_);
    while (true) {
        mpv_event* ev = mpv_wait_event(mpv_, 0);
        if (!ev || ev->event_id == MPV_EVENT_NONE) break;
        std::lock_guard<std::mutex> lk(m_);
        if (ev->event_id == MPV_EVENT_LOG_MESSAGE) {
            auto* lm = static_cast<mpv_event_log_message*>(ev->data);
            if (log_stderr_) fprintf(stderr, "[mpv/%s] %s: %s", lm->level, lm->prefix, lm->text);
            const int l = lm->log_level;
            const int lv = l <= MPV_LOG_LEVEL_ERROR ? LL_ERROR : l <= MPV_LOG_LEVEL_WARN ? LL_WARN
                         : l <= MPV_LOG_LEVEL_INFO ? LL_INFO : l <= MPV_LOG_LEVEL_V ? LL_VERBOSE : LL_DEBUG;
            applog(lv, std::string("mpv/") + (lm->prefix ? lm->prefix : ""), lm->text ? lm->text : "");
            continue;
        }
        if (ev->event_id == MPV_EVENT_END_FILE) {
            auto* ef = static_cast<mpv_event_end_file*>(ev->data);
            if (ef && ef->reason == MPV_END_FILE_REASON_ERROR) st_.last_error = mpv_error_string(ef->error);
            continue;
        }
        if (ev->event_id == MPV_EVENT_FILE_LOADED) {
            st_.last_error.clear();
            continue;
        }
        if (ev->event_id != MPV_EVENT_PROPERTY_CHANGE) continue;
        auto* pr = static_cast<mpv_event_property*>(ev->data);
        const std::string name = pr->name;
        const bool have = pr->format != MPV_FORMAT_NONE && pr->data;
        auto flag = [&]() { return have && pr->format == MPV_FORMAT_FLAG && *(int*)pr->data; };
        auto dbl = [&]() { return have && pr->format == MPV_FORMAT_DOUBLE ? *(double*)pr->data : 0.0; };
        auto str = [&]() -> std::string {
            return have && pr->format == MPV_FORMAT_STRING && *(char**)pr->data ? *(char**)pr->data : "";
        };
        if (name == "pause") st_.paused = flag();
        else if (name == "idle-active") st_.idle = flag();
        else if (name == "time-pos") {
            st_.time_pos = dbl();
            if (st_.start_time < 0 && have) st_.start_time = st_.time_pos;
        }
        else if (name == "duration") st_.duration = dbl();
        else if (name == "volume") st_.volume = dbl();
        else if (name == "mute") st_.muted = flag();
        else if (name == "seekable") st_.seekable = flag();
        else if (name == "demuxer-cache-duration") st_.cache_secs = dbl();
        else if (name == "container-fps") st_.fps = dbl();
        else if (name == "eof-reached") st_.eof = flag();
        else if (name == "video-frame-info/interlaced") st_.interlaced = flag();
        else if (name == "video-codec") st_.video_codec = str();
        else if (name == "audio-codec-name") st_.audio_codec = str();
        else if (name == "audio-params/hr-channels") st_.audio_channels = str();
        else if (name == "path") st_.path = str();
        else if (name == "video-params") {
            st_.vw = st_.vh = 0;
            if (have && pr->format == MPV_FORMAT_NODE) {
                const mpv_node* n = (const mpv_node*)pr->data;
                if (n->format == MPV_FORMAT_NODE_MAP)
                    for (int i = 0; i < n->u.list->num; i++) {
                        std::string k = n->u.list->keys[i];
                        if (k == "w") st_.vw = (int)node_int(n->u.list->values[i]);
                        else if (k == "h") st_.vh = (int)node_int(n->u.list->values[i]);
                    }
            }
            st_.has_video = st_.vw > 0;
        } else if (name == "demuxer-cache-state") {
            st_.buf_start = st_.buf_end = st_.cache_end = 0;
            if (have && pr->format == MPV_FORMAT_NODE) {
                const mpv_node* n = static_cast<mpv_node*>(pr->data);
                if (n->format == MPV_FORMAT_NODE_MAP)
                    for (int i = 0; i < n->u.list->num; i++) {
                        const std::string k = n->u.list->keys[i];
                        const mpv_node& v = n->u.list->values[i];
                        if (k == "cache-end" && v.format == MPV_FORMAT_DOUBLE) st_.cache_end = v.u.double_;
                        if (k == "seekable-ranges" && v.format == MPV_FORMAT_NODE_ARRAY && v.u.list->num > 0) {
                            // the last range is the one being appended to
                            const mpv_node& r = v.u.list->values[v.u.list->num - 1];
                            if (r.format == MPV_FORMAT_NODE_MAP)
                                for (int j = 0; j < r.u.list->num; j++) {
                                    const std::string rk = r.u.list->keys[j];
                                    const mpv_node& rv = r.u.list->values[j];
                                    double d = rv.format == MPV_FORMAT_DOUBLE ? rv.u.double_
                                               : rv.format == MPV_FORMAT_INT64 ? (double)rv.u.int64 : 0;
                                    if (rk == "start") st_.buf_start = d;
                                    else if (rk == "end") st_.buf_end = d;
                                }
                        }
                    }
            }
        } else if (name == "track-list") {
            st_.tracks.clear();
            if (have && pr->format == MPV_FORMAT_NODE) {
                const mpv_node* n = (const mpv_node*)pr->data;
                if (n->format == MPV_FORMAT_NODE_ARRAY)
                    for (int i = 0; i < n->u.list->num; i++) {
                        const mpv_node& t = n->u.list->values[i];
                        if (t.format != MPV_FORMAT_NODE_MAP) continue;
                        Track tr;
                        std::string ext;
                        for (int j = 0; j < t.u.list->num; j++) {
                            std::string k = t.u.list->keys[j];
                            const mpv_node& v = t.u.list->values[j];
                            if (k == "id") tr.id = (int)node_int(v);
                            else if (k == "type") tr.type = node_str(v);
                            else if (k == "codec") tr.codec = node_str(v);
                            else if (k == "lang") tr.lang = node_str(v);
                            else if (k == "title") tr.title = node_str(v);
                            else if (k == "selected") tr.selected = node_flag(v);
                            else if (k == "demux-channel-count") tr.channels = (int)node_int(v);
                            else if (k == "demux-w") tr.w = (int)node_int(v);
                            else if (k == "demux-h") tr.h = (int)node_int(v);
                            else if (k == "external-filename") ext = node_str(v);
                        }
                        // external ATSC 3.0 audio: the language comes from the MPD; AC-4
                        // reaches mpv decoded, so name the broadcast codec
                        auto em = ext_meta_.find(ext);
                        if (em != ext_meta_.end()) {
                            if (tr.lang.empty() || tr.lang == "und") tr.lang = em->second.lang;
                            if (em->second.codec.compare(0, 4, "ac-4") == 0) tr.codec = "ac4";
                            else if (tr.codec.empty()) tr.codec = em->second.codec;
                            tr.title.clear();
                        }
                        st_.tracks.push_back(tr);
                    }
            }
        }
    }
}

void Player::play_live(std::shared_ptr<LiveStream> s, const std::vector<ExtAudio>& extra_audio) {
    std::string url;
    std::vector<std::string> aurls;
    {
        std::lock_guard<std::mutex> lk(m_);
        for (auto& kv : streams_) kv.second->cancel();
        streams_.clear();
        ext_meta_.clear();
        url = "atsctv://live/" + std::to_string(next_id_++);
        streams_[url] = s;
        for (auto& a : extra_audio) {
            if (!a.s) continue;
            std::string u = "atsctv://audio/" + std::to_string(next_id_++);
            streams_[u] = a.s;
            ext_meta_[u] = a;
            aurls.push_back(u);
        }
        PlayerState fresh;  // keep only what outlives a stream
        fresh.idle = st_.idle;
        fresh.volume = st_.volume;
        fresh.muted = st_.muted;
        fresh.live = true;
        st_ = fresh;
    }
    apply_cache_options(true);
    // external audio (ATSC 3.0 delivers audio and video as separate streams);
    // the first one is the preferred track
    std::vector<mpv_node> items(aurls.size());
    for (size_t i = 0; i < aurls.size(); i++) {
        items[i].format = MPV_FORMAT_STRING;
        items[i].u.string = const_cast<char*>(aurls[i].c_str());
    }
    mpv_node list{};
    mpv_node_list nl{};
    nl.num = (int)items.size();
    nl.values = items.empty() ? nullptr : items.data();
    list.format = MPV_FORMAT_NODE_ARRAY;
    list.u.list = &nl;
    mpv_set_property(mpv_, "options/audio-files", MPV_FORMAT_NODE, &list);
    const char* cmd[] = {"loadfile", url.c_str(), "replace", nullptr};
    mpv_command_async(mpv_, 0, cmd);
}

void Player::set_live_buffer(int minutes, const std::string& dir) {
    live_buffer_min_ = std::max(0, minutes);
    live_buffer_dir_ = dir;
}

void Player::apply_cache_options(bool live) {
    // A live stream cannot be re-read, so mpv's demuxer cache is the pause
    // buffer: it keeps reading while paused and can seek back in what it
    // holds. Long buffers go to an (already unlinked) temporary file.
    const bool disk = live && live_buffer_min_ > 0 && !live_buffer_dir_.empty();
    // ~2.5 MB/s covers a full 19.39 Mb/s ATSC 1.0 multiplex program and typical ATSC 3.0 services
    const long long mb = disk ? std::max(64LL, (long long)live_buffer_min_ * 60 * 5 / 2) : 0;
    const std::string fw = disk ? std::to_string(mb) + "MiB" : "64MiB";
    const std::string back = disk ? std::to_string(mb) + "MiB" : live ? "48MiB" : "16MiB";
    // runtime option changes apply to the next loadfile
    mpv_set_property_string(mpv_, "options/cache-on-disk", disk ? "yes" : "no");
    if (disk && mpv_set_property_string(mpv_, "options/demuxer-cache-dir", live_buffer_dir_.c_str()) < 0)
        mpv_set_property_string(mpv_, "options/cache-dir", live_buffer_dir_.c_str());  // mpv before 0.35
    mpv_set_property_string(mpv_, "options/demuxer-max-bytes", fw.c_str());
    mpv_set_property_string(mpv_, "options/demuxer-max-back-bytes", back.c_str());
}

void Player::seek_live(double delta) {
    PlayerState s = state();
    if (!s.live) {
        seek(delta, true);
        return;
    }
    if (s.cache_end <= s.buf_start) return;
    double target = s.time_pos + delta;
    // mpv seeks only inside the seekable range, which ends at the newest
    // keyframe (up to a GOP, often 2 s for ATSC 3.0, before the newest data)
    if (target >= s.cache_end - 1.5 || target >= s.buf_end) {  // caught up
        go_live();
        return;
    }
    target = std::max(target, s.buf_start + 0.2);
    seek(target, false, true);
}

void Player::go_live() {
    PlayerState s = state();
    if (!s.live || s.cache_end <= s.buf_start) return;
    const double target = std::min(s.cache_end - 0.6, s.buf_end - 0.05);
    if (target - s.time_pos > 1.0) seek(target, false);
    if (s.paused) set_pause(false);
}

void Player::play_file(const std::string& path) {
    {
        std::lock_guard<std::mutex> lk(m_);
        for (auto& kv : streams_) kv.second->cancel();
        streams_.clear();
        ext_meta_.clear();
        st_.live = false;
        st_.start_time = -1;
        st_.time_pos = st_.duration = 0;
    }
    apply_cache_options(false);
    // an ATSC 3.0 recording keeps its audio next to the video: decoded
    // (.audio.mka, for AC-4) or as broadcast (.audio.mp4)
    std::string audio;
    if (path.size() > 4 && path.compare(path.size() - 4, 4, ".mp4") == 0) {
        for (const char* ext : {".audio.mka", ".audio.mp4"}) {
            std::string a = path.substr(0, path.size() - 4) + ext;
            if (FILE* f = fopen(a.c_str(), "rb")) {
                fclose(f);
                audio = a;
                break;
            }
        }
    }
    mpv_node item{}, list{};
    mpv_node_list nl{};
    item.format = MPV_FORMAT_STRING;
    item.u.string = const_cast<char*>(audio.c_str());
    nl.num = audio.empty() ? 0 : 1;
    nl.values = &item;
    list.format = MPV_FORMAT_NODE_ARRAY;
    list.u.list = &nl;
    mpv_set_property(mpv_, "options/audio-files", MPV_FORMAT_NODE, &list);
    const char* cmd[] = {"loadfile", path.c_str(), "replace", nullptr};
    mpv_command_async(mpv_, 0, cmd);
}

void Player::stop() {
    {
        std::lock_guard<std::mutex> lk(m_);
        for (auto& kv : streams_) kv.second->cancel();
        streams_.clear();
        st_.live = false;
    }
    const char* cmd[] = {"stop", nullptr};
    mpv_command_async(mpv_, 0, cmd);
}

void Player::set_pause(bool p) {
    int f = p ? 1 : 0;
    mpv_set_property_async(mpv_, 0, "pause", MPV_FORMAT_FLAG, &f);
}

void Player::seek(double secs, bool relative, bool exact) {
    std::string s = std::to_string(secs);
    const char* mode = relative ? (exact ? "relative+exact" : "relative") : (exact ? "absolute+exact" : "absolute");
    const char* cmd[] = {"seek", s.c_str(), mode, nullptr};
    mpv_command_async(mpv_, 0, cmd);
}

void Player::set_volume(double v) {
    v = std::max(0.0, std::min(130.0, v));
    mpv_set_property_async(mpv_, 0, "volume", MPV_FORMAT_DOUBLE, &v);
}

void Player::set_mute(bool m) {
    int f = m ? 1 : 0;
    mpv_set_property_async(mpv_, 0, "mute", MPV_FORMAT_FLAG, &f);
}

void Player::select_audio(int id) {
    std::string s = id > 0 ? std::to_string(id) : "auto";
    mpv_set_property_string(mpv_, "aid", s.c_str());
}

void Player::select_sub(int id) {
    std::string s = id > 0 ? std::to_string(id) : "no";
    mpv_set_property_string(mpv_, "sid", s.c_str());
}

void Player::set_option(const std::string& name, const std::string& value) {
    std::string v = value;
    // mpv < 0.38 has no deinterlace=auto (deinterlace is a plain flag there)
    if (name == "deinterlace" && v == "auto") {
        char* t = mpv_get_property_string(mpv_, "option-info/deinterlace/type");
        if (t && !strcmp(t, "Flag")) v = "yes";
        if (t) mpv_free(t);
    }
    int r = mpv_set_property_string(mpv_, name.c_str(), v.c_str());
    if (r < 0 && name == "deinterlace" && v == "auto") r = mpv_set_property_string(mpv_, name.c_str(), "yes");
    if (r < 0) fprintf(stderr, "mpv: %s=%s: %s\n", name.c_str(), value.c_str(), mpv_error_string(r));
}

void Player::set_aspect(const std::string& a) {
    mpv_set_property_string(mpv_, "video-aspect-override", a == "no" ? "-1" : a.c_str());
}

void Player::set_log_level(const std::string& lv) {
    log_level_ = lv;
    if (mpv_) mpv_request_log_messages(mpv_, lv.c_str());
}

std::vector<Player::Prop> Player::diag_props() {
    std::vector<Prop> v;
    if (!mpv_) return v;
    // section, label, property; '@' in front: the OSD form (units, rounding)
    static const char* props[][3] = {
        {"Playback", "File / stream", "path"},
        {"Playback", "Container", "file-format"},
        {"Playback", "Position", "@time-pos"},
        {"Playback", "Paused / idle", "pause"},
        {"Playback", "Speed", "@speed"},
        {"Playback", "Video sync mode", "video-sync"},
        {"Video", "Codec", "video-codec"},
        {"Video", "Codec name", "video-format"},
        {"Video", "Hardware decoding", "hwdec-current"},
        {"Video", "Size", "video-params/w"},
        {"Video", "Height", "video-params/h"},
        {"Video", "Display aspect", "video-params/aspect"},
        {"Video", "Pixel format", "video-params/pixelformat"},
        {"Video", "Hardware format", "video-params/hw-pixelformat"},
        {"Video", "Colour matrix", "video-params/colormatrix"},
        {"Video", "Primaries", "video-params/primaries"},
        {"Video", "Transfer", "video-params/gamma"},
        {"Video", "Range", "video-params/colorlevels"},
        {"Video", "Chroma location", "video-params/chroma-location"},
        {"Video", "Interlaced frame", "video-frame-info/interlaced"},
        {"Video", "Top field first", "video-frame-info/tff"},
        {"Video", "Picture type", "video-frame-info/picture-type"},
        {"Video", "Deinterlacing", "deinterlace"},
        {"Video", "Filters", "vf"},
        {"Video", "Container rate", "container-fps"},
        {"Video", "Measured rate", "estimated-vf-fps"},
        {"Video", "Display rate", "display-fps"},
        {"Video", "Bit rate", "@video-bitrate"},
        {"Video", "Output", "current-vo"},
        {"Audio", "Codec", "audio-codec"},
        {"Audio", "Codec name", "audio-codec-name"},
        {"Audio", "Sample format", "audio-params/format"},
        {"Audio", "Sample rate", "audio-params/samplerate"},
        {"Audio", "Channels", "audio-params/hr-channels"},
        {"Audio", "Output channels", "audio-out-params/hr-channels"},
        {"Audio", "Output rate", "audio-out-params/samplerate"},
        {"Audio", "Bit rate", "@audio-bitrate"},
        {"Audio", "Output driver", "current-ao"},
        {"Audio", "Device", "audio-device"},
        {"Audio", "Filters", "af"},
        {"Audio", "Volume", "volume"},
        {"Sync", "A/V offset", "@avsync"},
        {"Sync", "Total A/V correction", "@total-avsync-change"},
        {"Sync", "Frames dropped (output)", "frame-drop-count"},
        {"Sync", "Frames dropped (decoder)", "decoder-frame-drop-count"},
        {"Sync", "Frames delayed", "vo-delayed-frame-count"},
        {"Sync", "Mistimed frames", "mistimed-frame-count"},
        {"Sync", "Vsync jitter", "vsync-jitter"},
        {"Cache", "Buffered ahead", "@demuxer-cache-duration"},
        {"Cache", "Newest data at", "@demuxer-cache-time"},
        {"Cache", "Input rate", "@cache-speed"},
        {"Cache", "Cache in use", "@cache-buffering-state"},
        {"Cache", "Seekable", "seekable"},
        {"Cache", "Partially seekable", "partially-seekable"},
        {"Versions", "mpv", "mpv-version"},
        {"Versions", "FFmpeg", "ffmpeg-version"},
    };
    for (auto& p : props) {
        const bool osd = p[2][0] == '@';
        const char* name = osd ? p[2] + 1 : p[2];
        char* s = osd ? mpv_get_property_osd_string(mpv_, name) : mpv_get_property_string(mpv_, name);
        Prop x;
        x.section = p[0];
        x.name = p[1];
        x.value = s ? s : "";
        if (s) mpv_free(s);
        if (x.value.empty()) x.value = "-";
        v.push_back(std::move(x));
    }
    // merge width and height into one line
    for (size_t i = 0; i + 1 < v.size(); i++)
        if (v[i].name == "Size" && v[i + 1].name == "Height") {
            if (v[i].value != "-") v[i].value += " x " + v[i + 1].value;
            v.erase(v.begin() + (long)i + 1);
            break;
        }
    return v;
}

std::string Player::get_string(const std::string& prop) {
    if (!mpv_) return "";
    char* v = mpv_get_property_string(mpv_, prop.c_str());
    std::string r = v ? v : "(unavailable)";
    if (v) mpv_free(v);
    return r;
}

int Player::command_string(const std::string& cmd) { return mpv_ ? mpv_command_string(mpv_, cmd.c_str()) : -1; }

void Player::set_zoom(double z) { mpv_set_property_async(mpv_, 0, "panscan", MPV_FORMAT_DOUBLE, &z); }

PlayerState Player::state() {
    std::lock_guard<std::mutex> lk(m_);
    PlayerState s = st_;
    // AC-4 is decoded before mpv sees it: report the broadcast codec
    for (auto& t : s.tracks)
        if (t.type == "audio" && t.selected && t.codec == "ac4") s.audio_codec = "ac4";
    return s;
}

}  // namespace tv
