// SPDX-License-Identifier: GPL-3.0-or-later
// The TV user interface (Dear ImGui overlays on top of the video).
#pragma once

#include "applog.h"
#include "engine.h"
#include "model.h"
#include "player.h"

#include <SDL.h>

#include <deque>
#include <functional>
#include <map>
#include <string>
#include <vector>

struct ImFont;

namespace tv {

struct AppCtx {
    Settings* settings = nullptr;
    ChannelList* channels = nullptr;
    Guide* guide = nullptr;
    Schedule* schedule = nullptr;
    Engine* engine = nullptr;
    Player* player = nullptr;
    std::function<void(bool)> set_fullscreen;
    std::function<bool()> is_fullscreen;
    std::function<void()> quit;
    std::function<void(const std::string&)> set_title;  // window title
    std::string tuner_error;
    bool virtual_tuner = false;
};

class Ui {
public:
    explicit Ui(AppCtx& c);
    // Font atlas and style for an interface scale (layout in points) and the
    // display's pixels per point (fonts are rasterized at that resolution);
    // call before ImGui::NewFrame when either changes.
    bool fonts_need_rebuild(float scale, float fb_scale) const;
    void build_fonts(float scale, float fb_scale);
    float scale() const { return scale_; }

    void on_key(const SDL_KeyboardEvent& e);
    void on_mouse_activity();
    void on_mouse_wheel(float dy);
    void on_double_click();
    void frame();  // logic + ImGui drawing (between NewFrame and Render)
    void start();  // after construction: tune the last channel or show the welcome screen
    bool wants_cursor() const;
    // scripted control (autotest): "scan A B", "panel NAME", "tune N.M", "diag on|off|tab N",
    // "inspect RF", "report PATH"
    void command(const std::string& cmd);

private:
    enum Panel { P_NONE, P_CHANNELS, P_GUIDE, P_SETTINGS, P_SCAN, P_RECORDINGS, P_HELP };
    // actions
    void tune(const Channel& ch, bool show_osd = true);
    void channel_step(int dir);
    void previous_channel();
    void commit_number();
    void toggle_captions();
    void cycle_audio();
    void toggle_record();
    void set_volume(double v);
    void toggle_mute();
    void set_ui_size(double v);  // the interface size setting (1 = automatic)
    float top_inset() const;     // points to keep free at the top (camera housing)
    void show_osd(double secs = -1);
    void toast(const std::string& s, double secs = 3.5);
    void play_recording(const std::string& path);
    void back_to_live();
    void open_panel(Panel p);
    void guide_move(int drow, int dcol);
    void guide_activate(bool record);
    void schedule_event(const Channel& ch, const Event& e);
    // drawing
    void draw_video_state();
    void draw_welcome();
    void draw_osd();
    void draw_number_entry();
    void draw_channels();
    void draw_guide();
    void draw_signal();
    void draw_settings();
    void draw_scan();
    void draw_recordings();
    void draw_help();
    void draw_toasts();
    void draw_toolbar();
    void draw_playback_bar();
    void draw_event_popup();
    // diagnostics window and RF inspection (ui_diag.cpp)
    enum DiagTab { DT_OVERVIEW, DT_RF, DT_DEMOD, DT_STREAM, DT_PLAYER, DT_LOG, DT_COUNT };
    void diag_show(bool on);
    void diag_sample();    // histories (every frame, cheap)
    void diag_refresh();   // snapshots while the window is open
    void draw_diag();
    void diag_header();
    void diag_overview();
    void diag_rf();
    void diag_demod();
    void diag_demod_a1();
    void diag_demod_a3();
    void diag_stream();
    void diag_player();
    void diag_log();
    void diag_tuning();
    void draw_inspect_banner();
    std::string diag_report();
    bool diag_save_report(const std::string& path, std::string* saved);
    void waterfall_push(const std::vector<float>& spec);
    void waterfall_draw(float x0, float x1, float h);  // spans screen x0..x1, like the spectrum
    void inspect(int rf);
    void end_inspect();
    // helpers
    std::string channel_label(const Channel& c) const;
    bool now_next(const Channel& c, Event* cur, Event* nxt) const;
    int64_t now() const;
    void apply_player_settings();
    void refresh_recordings();

    AppCtx& c_;
    float scale_ = 0, fb_scale_ = 0;
    ImFont* f_small_ = nullptr;
    ImFont* f_body_ = nullptr;
    ImFont* f_medium_ = nullptr;
    ImFont* f_large_ = nullptr;
    ImFont* f_huge_ = nullptr;

    Panel panel_ = P_NONE;
    bool show_signal_ = false;
    double osd_until_ = 0, mouse_until_ = 0;
    std::string number_;
    double number_until_ = 0;
    struct Toast {
        std::string text;
        double until;
    };
    std::deque<Toast> toasts_;
    // player hand-off
    bool live_playing_ = false;
    std::string file_playing_;  // recording being played back ("" = live)
    bool captions_on_ = false;
    int want_audio_track_ = -1;
    double tuned_at_ = 0;
    std::string last_key_;
    // channel list
    int list_sel_ = 0;
    bool list_scroll_ = false;
    // guide
    int g_row_ = 0, g_row0_ = 0;
    int64_t g_t0_ = 0;     // left edge of the grid
    int64_t g_focus_ = 0;  // time under the cursor
    bool g_popup_ = false;
    Channel g_pop_ch_;
    Event g_pop_ev_;
    // recordings
    struct RecFile {
        std::string path, name;
        uint64_t size = 0;
        int64_t mtime = 0;
    };
    std::vector<RecFile> rec_files_;
    double rec_refresh_ = 0;
    int rec_tab_ = 0;           // 0 recorded, 1 scheduled
    bool rec_tab_force_ = false;  // select rec_tab_ in the tab bar on the next frame
    int rec_sel_ = 0;
    bool rec_scroll_ = false;
    std::string del_confirm_;  // path (or "#id") armed for deletion
    double del_until_ = 0;
    void recordings_key(SDL_Keycode k);
    void skip(double secs);  // rewind / fast-forward live TV (pause buffer) or a recording
    void delete_recording(const std::string& path);
    // settings edit copy
    Settings edit_;
    bool edit_dirty_ = false;
    int set_tab_force_ = -1;  // settings tab to select on the next frame (testing)
    // signal history
    std::deque<float> snr_hist_;
    double snr_hist_t_ = 0;
    // scan
    int scan_first_ = 2, scan_last_ = 36;
    int scan_mode_ = 0;  // 0 a range of RF channels, 1 the RF channels in the list, 2 one RF channel
    int scan_one_ = 14;
    bool scan_keep_ = false;
    bool scan_show_empty_ = true;
    double last_tick_ = 0;
    // diagnostics
    bool diag_open_ = false, diag_hovered_ = false;
    int diag_tab_force_ = -1;
    bool diag_freeze_ = false;
    double diag_snap_t_ = 0, diag_props_t_ = 0, diag_hist_t_ = 0, diag_eng_t_ = 0;
    TunerDiag dt_;
    EngineDiag de_;
    std::vector<Player::Prop> dprops_;
    struct Series {
        std::deque<float> v;
        void add(float x) {
            v.push_back(x);
            while (v.size() > 480) v.pop_front();  // 4 minutes at 2 Hz
        }
    };
    Series h_snr_, h_level_, h_err_, h_rate_;
    uint64_t h_err0_ = 0, h_pk0_ = 0;
    int h_rf_ = -1;
    std::vector<float> spec_peak_;
    bool spec_peak_hold_ = false;
    uint64_t spec_seq_ = ~0ull;
    unsigned wf_tex_ = 0;
    std::vector<uint32_t> wf_img_, wf_lin_;
    int wf_w_ = 0, wf_rows_ = 0, wf_head_ = 0, wf_rf_ = -1;
    bool wf_dirty_ = false, wf_auto_ = true;
    float wf_lo_ = -110, wf_hi_ = -50;
    int plp_sel_ = 0;
    std::map<int, std::pair<uint64_t, double>> plp_prev_;  // PLP id: (blocks ok, time)
    std::map<int, double> plp_mbps_;
    int log_min_ = LL_INFO;
    bool log_rx_ = true, log_mpv_ = true, log_app_ = true, log_follow_ = true;
    char log_find_[96] = "";
    // the log as last read and filtered (rebuilt when a line arrives or a filter changes)
    std::vector<LogLine> log_all_;
    std::vector<size_t> log_shown_;
    uint64_t log_seq_ = ~0ull;
    std::string log_key_;
    bool inspecting_ = false;
    int inspect_rf_ = 14, tuning_rf_seen_ = 0;
    float diag_scroll_req_ = -1;  // testing: scroll the open tab
};

}  // namespace tv
